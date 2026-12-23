#pragma once

#include <cstdint>

namespace input {

// One controller snapshot, normalised. Sticks and triggers have their dead zones removed.
struct Pad {
    bool connected = false;
    float lx = 0, ly = 0;   // left stick, -1..1 (up = +y)
    float rx = 0, ry = 0;   // right stick
    float lt = 0, rt = 0;   // triggers, 0..1
    uint16_t held = 0;      // buttons down now (XINPUT_GAMEPAD_* bits)
    uint16_t pressed = 0;   // buttons that went down since the previous poll
};

// Reads the controller the game is being played with, after the game's own input update
// (game_pad.hpp), so whatever works in the game works here: Xbox and PlayStation
// controllers, keyboard and mouse, and the player's bindings. When that cannot be read it
// falls back to the system's XInput. Works while game scripts are frozen. One caller, once
// per camera frame: `pressed` covers the time since the previous call.
Pad pad_poll() noexcept;

} // namespace input
