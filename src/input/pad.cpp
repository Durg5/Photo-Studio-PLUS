#include "input/pad.hpp"

#include <windows.h>

#include <xinput.h>

#include <cmath>

namespace input {

namespace {

using GetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);

GetStateFn load_get_state() noexcept
{
    // Load XInput from the system folder by full path: a runner may keep its own
    // xinput1_4.dll (a mod loader proxy) next to the game.
    wchar_t path[MAX_PATH];
    const UINT n = GetSystemDirectoryW(path, MAX_PATH);
    if (n == 0 || n + 16 >= MAX_PATH)
        return nullptr;
    lstrcatW(path, L"\\xinput1_4.dll");
    HMODULE mod = LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod)
        return nullptr;
    return reinterpret_cast<GetStateFn>(GetProcAddress(mod, "XInputGetState"));
}

float stick(SHORT v, SHORT dead) noexcept
{
    const float f = static_cast<float>(v);
    const float d = static_cast<float>(dead);
    if (std::fabs(f) <= d)
        return 0.0f;
    const float out = (std::fabs(f) - d) / (32767.0f - d);
    return std::copysign(out > 1.0f ? 1.0f : out, f);
}

float trigger(BYTE v) noexcept
{
    if (v <= XINPUT_GAMEPAD_TRIGGER_THRESHOLD)
        return 0.0f;
    return static_cast<float>(v - XINPUT_GAMEPAD_TRIGGER_THRESHOLD) /
           static_cast<float>(255 - XINPUT_GAMEPAD_TRIGGER_THRESHOLD);
}

GetStateFn g_get_state = nullptr;
bool g_loaded = false;
uint16_t g_prev = 0;
DWORD g_slot = 0;

} // namespace

Pad pad_poll() noexcept
{
    if (!g_loaded) {
        g_loaded = true;
        g_get_state = load_get_state();
    }
    Pad pad;
    if (!g_get_state)
        return pad;

    XINPUT_STATE st{};
    // Stay on the last slot that answered; probe the others only when it stops.
    if (g_get_state(g_slot, &st) != ERROR_SUCCESS) {
        bool found = false;
        for (DWORD i = 0; i < XUSER_MAX_COUNT && !found; ++i) {
            if (i != g_slot && g_get_state(i, &st) == ERROR_SUCCESS) {
                g_slot = i;
                found = true;
            }
        }
        if (!found) {
            g_prev = 0;
            return pad;
        }
    }

    const XINPUT_GAMEPAD& g = st.Gamepad;
    pad.connected = true;
    pad.lx = stick(g.sThumbLX, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE);
    pad.ly = stick(g.sThumbLY, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE);
    pad.rx = stick(g.sThumbRX, XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE);
    pad.ry = stick(g.sThumbRY, XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE);
    pad.lt = trigger(g.bLeftTrigger);
    pad.rt = trigger(g.bRightTrigger);
    pad.held = g.wButtons;
    pad.pressed = static_cast<uint16_t>(g.wButtons & ~g_prev);
    g_prev = g.wButtons;
    return pad;
}

} // namespace input
