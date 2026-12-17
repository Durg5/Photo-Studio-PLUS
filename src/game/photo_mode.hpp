#pragma once

#include <cstdint>

#include <vise.hpp>

namespace game {

struct PhotoModeState {
    bool open = false;          // photo mode is up
    bool world_held = false;    // the world-hold gate is closed (time frozen)
    uintptr_t camera = 0;       // the photo camera object while open, else 0
    bool script_seen = false;   // photo mode's script thread was found
};

// Installs the camera-update hook. Call once at init, after sites are resolved.
bool photo_mode_install() noexcept;

// Advances detection; call once per frame on the script fiber.
// Fires open/close transitions (logs, host event, restores state on close).
void photo_mode_tick(const vise::Host& host) noexcept;

const PhotoModeState& photo_mode() noexcept;

// True while the photo camera has updated recently. Any thread.
bool photo_camera_live() noexcept;

// World-hold gate from the three gate bytes; false if unreadable.
bool read_world_held(bool& held) noexcept;

} // namespace game
