#pragma once

#include <cstdint>

namespace game {

// Keeps a long lens from filling the video memory. The game widens its texture streaming
// distances with the zoom and has no upper bound; while photo mode is open the plugin caps
// that, and lowers the cap further only when video memory is nearly full. Nothing outside
// photo mode changes: the game recomputes the values on every update.
// `[streaming] tele_zoom_limit` in PhotoStudioPlus.ini: default 6, 0 = off.
bool tele_stream_install() noexcept;

// Camera thread, every photo camera frame: follows memory use, sets the cap, and logs when
// something changed (at most every two seconds).
void tele_stream_camera_frame(uintptr_t cam_obj, bool fresh) noexcept;

// At plugin shutdown, once the hooks are gone.
void tele_stream_uninstall() noexcept;

} // namespace game
