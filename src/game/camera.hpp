#pragma once

#include <cstdint>

namespace game {

// Called by the camera update detour after the game's own update, on the game thread,
// once per frame while photo mode is open. `fresh` is true on the first frame of a session.
// Reads the controller and, while free camera is on, overwrites the camera's pose and FOV.
void camera_frame(uintptr_t cam, bool fresh) noexcept;

// Called by the camera update detour BEFORE the game's own update, on the game thread.
// While the plugin's pose is the view, writes it into the fields the update builds its
// pose from (not just over the result), so everything the game derives from the camera's
// position this frame, depth of field included, uses the Studio/shot pose. Puts the game's
// own values back when the plugin stops driving. `[studio] drive_source=0` turns it off.
void camera_pre_update(uintptr_t cam_obj, bool fresh) noexcept;

// Camera thread, after camera_frame: what super debug keeps about this frame.
void camera_trace(uintptr_t cam_obj, bool fresh) noexcept;

// Sub-pixel offset for the next rendered frames, in pixels, measured against a viewport
// `view_height` pixels tall. Zero, zero cancels it. Any thread; applied on the camera thread.
void camera_jitter_px(float x, float y, float view_height) noexcept;

// How many camera frames have run since the plugin loaded; the capture waits on this.
uint64_t camera_frames() noexcept;

// True while the plugin's own pose is the one being rendered (Studio camera or shot camera),
// i.e. while a sub-pixel offset can reach the screen.
bool camera_owns_pose() noexcept;

// Camera thread only (photo mode's camera update): switches the Studio camera on or off,
// the same switch the L3+R3 tap makes. `cam_obj` is this frame's photo camera; the Studio
// camera places itself from it the first time in a session.
void camera_set_studio(bool on, uintptr_t cam_obj) noexcept;

// True while the Studio camera is the view. Any thread.
bool camera_studio_on() noexcept;

// Which camera the view comes from. Shot is the locked shot camera, and is only a view while
// something is locked.
enum class View : uint8_t { Game, Studio, Shot };

// Camera thread only: switch the view the way the menu row does.
void camera_set_view(View v, uintptr_t cam_obj) noexcept;
// Any thread: the view actually in use (Shot falls back to Game when nothing is locked).
View camera_view() noexcept;

// True while a shot camera is locked. Any thread.
bool camera_shot_locked() noexcept;
// Camera thread only: drop the locked shot camera.
void camera_shot_reset() noexcept;
// Camera thread only: lock the shot camera where the current view is (the same as holding
// L3 + R3). False when the camera could not be read.
bool camera_shot_lock_here(uintptr_t cam_obj) noexcept;

// Bypasses (or restores) the photo camera's collision push, so either camera can go
// right up to and into bodies and walls. Any thread; apply while photo mode is closed.
bool camera_noclip(bool on) noexcept;
bool camera_noclip_on() noexcept;

// Motion blur strength for photos, 0..100, or -1 for the game's own (05t route E).
// Forced to 0 while a long exposure averages frames.
void camera_set_motion_blur(int pct) noexcept;
int camera_motion_blur() noexcept;

// Shows a short message in the corner label for a few seconds instead of the usual words.
// Any thread; the words must live as long as the notice (string literals are fine).
void camera_notice(const char* words) noexcept;

} // namespace game
