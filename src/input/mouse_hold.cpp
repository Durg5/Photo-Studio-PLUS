#include "input/mouse_hold.hpp"

#include "capture/grab.hpp"
#include "core/log.hpp"

#include <windows.h>

#include <atomic>

namespace input {
namespace {

HHOOK g_hook = nullptr; // camera thread, and unload
std::atomic<ULONGLONG> g_held_at{0}; // last camera frame with the overlay open; 0 = not held
std::atomic<int> g_inside{0};

constexpr ULONGLONG kStaleMs = 400; // photo mode closed: nothing is held

bool drop(const MSG& m) noexcept
{
    switch (m.message) {
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONDBLCLK:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONDBLCLK:
    case WM_XBUTTONDOWN:
    case WM_XBUTTONDBLCLK:
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
        return true;
    case WM_INPUT: {
        RAWINPUT in{};
        UINT size = sizeof in;
        if (GetRawInputData(reinterpret_cast<HRAWINPUT>(m.lParam), RID_INPUT, &in, &size,
                            sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1) ||
            in.header.dwType != RIM_TYPEMOUSE)
            return false;
        constexpr USHORT kUps = RI_MOUSE_LEFT_BUTTON_UP | RI_MOUSE_RIGHT_BUTTON_UP |
                                RI_MOUSE_MIDDLE_BUTTON_UP | RI_MOUSE_BUTTON_4_UP | RI_MOUSE_BUTTON_5_UP;
        return !(in.data.mouse.usButtonFlags & kUps);
    }
    default:
        return false;
    }
}

LRESULT CALLBACK on_message(int code, WPARAM removed, LPARAM lp)
{
    g_inside.fetch_add(1, std::memory_order_acq_rel);
    const ULONGLONG at = g_held_at.load(std::memory_order_relaxed);
    if (code == HC_ACTION && removed == PM_REMOVE && at && GetTickCount64() - at <= kStaleMs) {
        auto* m = reinterpret_cast<MSG*>(lp);
        if (drop(*m))
            m->message = WM_NULL;
    }
    const LRESULT r = CallNextHookEx(nullptr, code, removed, lp);
    g_inside.fetch_sub(1, std::memory_order_acq_rel);
    return r;
}

} // namespace

void mouse_hold_frame(bool open) noexcept
{
    static bool s_tried = false;
    g_held_at.store(open ? GetTickCount64() : 0, std::memory_order_relaxed);
    if (!open || g_hook || s_tried)
        return;
    // Placed the first time the overlay opens and kept: it does nothing while closed.
    s_tried = true;
    const auto window = static_cast<HWND>(capture::grab_window());
    const DWORD thread = window ? GetWindowThreadProcessId(window, nullptr) : 0;
    if (thread)
        g_hook = SetWindowsHookExW(WH_GETMESSAGE, &on_message, nullptr, thread);
    if (g_hook)
        PSP_INFO("overlay: holding the mouse while it is open");
    else
        PSP_WARN("overlay: the mouse cannot be held (error %lu); it still moves the view", GetLastError());
}

void mouse_hold_stop() noexcept
{
    g_held_at.store(0, std::memory_order_relaxed);
    if (!g_hook)
        return;
    UnhookWindowsHookEx(g_hook);
    g_hook = nullptr;
    for (int i = 0; i < 100 && g_inside.load(std::memory_order_acquire); ++i)
        Sleep(1);
}

} // namespace input
