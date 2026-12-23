#pragma once

namespace input {

// Keeps the mouse from the game while the settings overlay is open. The mouse reaches the
// game's window as messages; while held, movement, presses and the wheel are dropped as they
// are read. Releases pass, so no button is left stuck. The keyboard needs nothing here: the
// runner turns it into controller input, which game_pad hides, and the overlay's own key has
// to keep working.

// Camera thread, every photo mode camera frame.
void mouse_hold_frame(bool open) noexcept;

// At unload.
void mouse_hold_stop() noexcept;

} // namespace input
