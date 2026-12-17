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

// Reads the first connected controller through the system's XInput.
// The host process's own XInput is used (not the game's input path), so it works
// while game scripts are frozen. Safe to call from any one thread at a time.
Pad pad_poll() noexcept;

} // namespace input
