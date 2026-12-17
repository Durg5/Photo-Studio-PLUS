#pragma once

#include <cstdint>

namespace game {

// Hooks the pause/time module so the plugin can let the world run while photo
// mode holds it (for long exposures). Call once at load, after sites resolve.
bool timeflow_install() noexcept;

// While true, every pass of the time module runs as if the world were not held:
// the hold bytes are cleared for the call and put back right after it, so photo
// mode's own state is never changed. Safe from any thread.
void timeflow_release(bool on) noexcept;

// Milliseconds since the time module last ran (0 before it ran), and a one-shot log of the
// thread that runs it (its instruction pointer and the game/plugin return addresses on its
// stack), for finding out where the game stopped when a long exposure stalls it.
unsigned long long timeflow_ms_since_pass() noexcept;
// In-car stall: if a released pass has stalled on a short step barrier, release that
// gate through the game's own gate fn (05p). Call from the capture loop (game thread).
void timeflow_stall_rescue(bool after_shot = false) noexcept;
void timeflow_dump_update_thread() noexcept;
void timeflow_dump_all_threads() noexcept;
void timeflow_dump_jobs(const char* when) noexcept;
void timeflow_dump_lanes(const char* when) noexcept;

// Puts back a hold a released pass left open. Call at unload, after hooks are gone.
void timeflow_uninstall() noexcept;

// Time scale (0.001..1) for released passes. Safe from any thread.
void timeflow_set_scale(float scale) noexcept;

// Engine-timed passes: while on (slice > 0), each released pass advances the world by
// `slice_s` seconds of game time, whatever the frame rate: the scale for a pass comes from
// the engine's own frame time, and what each pass really advanced is read back from the
// game clock. 0 turns it off (the plain scale is used). Safe from any thread.
void timeflow_set_slice(float slice_s) noexcept;
// Game time the world advanced in released passes since the last release, in seconds,
// as the game clock counted it; and how many released passes that took.
double timeflow_game_seconds() noexcept;
uint32_t timeflow_passes() noexcept;

// True while released passes are on (a capture or the pool guard is using them).
bool timeflow_released() noexcept;

// For the photo's metadata: stall rescues and shared-block waits during the last exposure.
uint32_t timeflow_rescues() noexcept;
uint32_t timeflow_block_waits() noexcept;

} // namespace game
