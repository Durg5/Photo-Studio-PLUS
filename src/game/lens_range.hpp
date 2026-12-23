#pragma once

#include <cstdint>

namespace game {

// Widens photo mode's own Focus Distance and Aperture sliders, and keeps an autofocus
// distance from being undone by the next camera setting.
//
// Nothing in the game's own data is changed: the detours replace results as they are
// computed, so without the hooks (or past an unknown build) the sliders are stock.
// ini, [studio]: focus_max_m (default 1000; 0 = stock 20 m) and aperture_min_x10 (lowest
// f-number times ten, default 10; 0 = stock).
void lens_range_install() noexcept;

// First camera frame of a photo-mode session.
void lens_range_session_start() noexcept;

// Script fiber: takes over changed range settings while photo mode is closed.
void lens_range_tick() noexcept;

// The ends of the Focus Distance slider now, and the position (0..1) for a distance.
float lens_focus_max() noexcept;
float lens_focus_min() noexcept;
float lens_focus_slider(float metres) noexcept;

// Autofocus wrote `slider` over `before` in the photo state: the script's next send keeps it,
// and the row catches up at the next press on it. False when the script's sends can't be
// reached on this build, so the value has to be held in place instead. Any thread.
bool lens_focus_handover(float slider, float before) noexcept;

} // namespace game
