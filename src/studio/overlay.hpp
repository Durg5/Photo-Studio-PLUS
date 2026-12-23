#pragma once

#include "input/pad.hpp"

#include <vise.hpp>

#include <cstdint>

// The settings overlay: every setting of PhotoStudioPlus.ini in a panel over photo mode,
// changed while you look at the scene. Drawn through the host's overlay drawing, which goes
// on while photo mode holds the game's scripts.

namespace studio {

// Registers drawing and the keyboard key. `host` must stay valid until overlay_stop.
void overlay_start(const vise::Host& host) noexcept;
void overlay_stop() noexcept;

// Photo camera thread, once per frame. Opens, closes and moves the overlay, and puts
// `pad` at rest while it is open. Returns the inputs to hide from the game's control layer
// (0 = none).
uint32_t overlay_camera_frame(input::Pad& pad, bool fresh) noexcept;

// Frames shown on screen since load, and whether they are being counted. Any thread.
uint64_t overlay_presents() noexcept;
bool overlay_counts_presents() noexcept;

} // namespace studio
