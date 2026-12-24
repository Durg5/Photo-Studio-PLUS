#pragma once

namespace game {

// Lays the chosen photo look over photo mode's picture (`[photo] look`, `look_strength`).
// The game sets its colour values again every frame, so nothing has to be put back when the
// look is switched off or photo mode closes.
bool look_install() noexcept;

// Super debug: every colour value the frame was drawn with, and those of photo mode's sliders.
void look_trace() noexcept;

} // namespace game
