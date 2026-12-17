#pragma once

namespace game {

// Keeps people drawn fully opaque while photo mode is open, however close the camera gets.
// Outside photo mode the game's own near-camera fade (first person included) is untouched.
bool fade_install() noexcept;

// Photo camera thread, every frame; on the first frame of a session it switches off the
// hide-when-inside call (undone when photo mode closes, through the restore ledger).
void fade_camera_frame(bool fresh) noexcept;

// Logs the hook's counters (diagnostic).
void fade_report() noexcept;

} // namespace game
