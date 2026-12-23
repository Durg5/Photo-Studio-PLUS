#include "input/pad.hpp"

#include "core/log.hpp"
#include "input/game_pad.hpp"
#include "input/pad_core.hpp"

#include <windows.h>

#include <xinput.h>

namespace input {

namespace {

static_assert(button::kUp == XINPUT_GAMEPAD_DPAD_UP && button::kDown == XINPUT_GAMEPAD_DPAD_DOWN &&
              button::kLeft == XINPUT_GAMEPAD_DPAD_LEFT && button::kRight == XINPUT_GAMEPAD_DPAD_RIGHT &&
              button::kStart == XINPUT_GAMEPAD_START && button::kBack == XINPUT_GAMEPAD_BACK &&
              button::kL3 == XINPUT_GAMEPAD_LEFT_THUMB && button::kR3 == XINPUT_GAMEPAD_RIGHT_THUMB &&
              button::kLB == XINPUT_GAMEPAD_LEFT_SHOULDER && button::kRB == XINPUT_GAMEPAD_RIGHT_SHOULDER &&
              button::kA == XINPUT_GAMEPAD_A && button::kB == XINPUT_GAMEPAD_B &&
              button::kX == XINPUT_GAMEPAD_X && button::kY == XINPUT_GAMEPAD_Y);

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
    return without_dead_zone(static_cast<float>(v) / 32767.0f, static_cast<float>(dead) / 32767.0f);
}

bool game_has_focus() noexcept
{
    DWORD pid = 0;
    const HWND window = GetForegroundWindow();
    return window && GetWindowThreadProcessId(window, &pid) && pid == GetCurrentProcessId();
}

GetStateFn g_get_state = nullptr;
bool g_loaded = false;
uint16_t g_prev = 0;
DWORD g_slot = 0;
ULONGLONG g_next_probe = 0;

// The system controller API: sees Xbox-type controllers only, and the raw device rather
// than what the player bound. Used when the game's own input cannot be read.
Pad system_pad_poll() noexcept
{
    if (!g_loaded) {
        g_loaded = true;
        g_get_state = load_get_state();
    }
    Pad pad;
    if (!g_get_state)
        return pad;

    // Asking for an empty slot is slow, so with no controller at all ask once a second.
    const ULONGLONG now = GetTickCount64();
    if (now < g_next_probe)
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
            g_next_probe = now + 1000;
            return pad;
        }
    }

    const XINPUT_GAMEPAD& g = st.Gamepad;
    pad.connected = true;
    const uint16_t before = g_prev;
    g_prev = g.wButtons;
    if (!game_has_focus())
        return pad; // the controller is being used in another window
    pad.lx = stick(g.sThumbLX, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE);
    pad.ly = stick(g.sThumbLY, XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE);
    pad.rx = stick(g.sThumbRX, XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE);
    pad.ry = stick(g.sThumbRY, XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE);
    pad.lt = without_dead_zone(g.bLeftTrigger / 255.0f, kTriggerDead);
    pad.rt = without_dead_zone(g.bRightTrigger / 255.0f, kTriggerDead);
    pad.held = g.wButtons;
    pad.pressed = static_cast<uint16_t>(g.wButtons & ~before);
    return pad;
}

// What a player's log needs to answer "my buttons do nothing": which source is used, and
// whether anything reached it.
struct Report {
    static constexpr ULONGLONG kSessionGapMs = 1000, kQuietMs = 20000;
    ULONGLONG last = 0, opened = 0;
    int source = -1; // 1 = game, 0 = system
    int slot = -2;
    bool connected = false, saw_input = false, told_quiet = false;

    void frame(bool from_game, const GamePadStatus& status, const Pad& pad) noexcept
    {
        const ULONGLONG now = GetTickCount64();
        if (last == 0 || now - last > kSessionGapMs) {
            opened = now;
            source = -1;
            slot = -2;
            saw_input = told_quiet = false;
        }
        last = now;
        const int src = from_game ? 1 : 0;
        const int at = from_game ? status.slot : static_cast<int>(g_slot);
        if (src != source || at != slot || pad.connected != connected) {
            source = src;
            slot = at;
            connected = pad.connected;
            PSP_INFO("input: reading %s, slot %d, %s",
                     from_game ? "the game's own input (any controller, keyboard and mouse)"
                               : "the system controller API (Xbox-type controllers only)",
                     at, connected ? "connected" : "nothing connected");
        }
        if (!saw_input && is_active(pad)) {
            saw_input = true;
            PSP_INFO("input: first input after %llu ms: buttons 0x%04X, left (%.2f, %.2f), "
                     "right (%.2f, %.2f), triggers %.2f %.2f",
                     static_cast<unsigned long long>(now - opened), pad.held, pad.lx, pad.ly,
                     pad.rx, pad.ry, pad.lt, pad.rt);
        }
        if (!saw_input && !told_quiet && now - opened > kQuietMs) {
            told_quiet = true;
            PSP_INFO("input: nothing pressed in the first %llu s (game input %s, %s)",
                     static_cast<unsigned long long>(kQuietMs / 1000),
                     status.installed ? "hooked" : "not hooked",
                     status.updating ? "updating" : "not updating");
        }
    }
};

SourcePicker g_picker;
Report g_report;

} // namespace

Pad pad_poll() noexcept
{
    GamePadStatus status;
    const Pad game = game_pad_take(status);
    const Pad system = g_picker.needs_system(status.installed) ? system_pad_poll() : Pad{};
    const bool from_game = g_picker.use_game(status.installed, is_active(game), is_active(system));
    const Pad& pad = from_game ? game : system;
    g_report.frame(from_game, status, pad);
    return pad;
}

} // namespace input
