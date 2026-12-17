#pragma once

#include <vise.hpp>

#include <cstdint>

namespace game {

// Diagnostic for the near-camera body fade: finds the local player's object on the script
// fiber and logs its vtable and the alpha bytes; while photo mode is open the camera
// thread logs the same bytes whenever they change.
void ped_probe_tick(const vise::Host& host) noexcept;
void ped_probe_camera_frame() noexcept;

} // namespace game
