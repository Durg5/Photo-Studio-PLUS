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
// Completes a live grade/look fade at once (the game's own bank copy), so a long exposure
// integrates one look instead of a drifting one. No-op when no fade is running.
void timeflow_look_commit() noexcept;
// Skips every secondary-motion step while the world is released (all hair/cloth, not just
// player-owned): `freeze_all_hair` under [photo], default 1.
void timeflow_set_freeze_all(int on) noexcept;
// What hair and cloth will do in the next exposure. Set the freezes first.
// With Frozen the exposure starts at the framed moment: no settle run, and no
// ramp of the world step.
enum class HairMotion {
    Loose,   // stepped by the game's own timing: needs the settle run and the ramp
    Frozen,  // not stepped at all (freeze_all_hair)
};
HairMotion timeflow_hair_motion() noexcept;
// Frozen hair in a vehicle: 0 holds it, 1 steps it on the graphics card
// with the world by the steps normal play took last.
void timeflow_set_vehicle_hair_sync(int on) noexcept;
// Holds the player's animation rate at 0.0 for the shot (TASK_SET_ANIM_RATE), so the body
// cannot drift from the frozen strands: `freeze_player_pose` under [photo], default 1.
void timeflow_set_pose_freeze(int on) noexcept;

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
// How long the coming exposure is, in seconds. In a vehicle, hair is held in one that is shorter
// than a hair step of the game and moves in every pass of a longer one.
void timeflow_set_exposure(float seconds) noexcept;
// The next release runs the world as in normal play: the game's own frame times at normal
// speed, its own hair, cloth and poses. Only the vehicle's controls are still held. Set it
// before the release; the end of the release clears it. Safe from any thread.
void timeflow_set_real_time(bool on) noexcept;
bool timeflow_real_time() noexcept;
// Game time the world advanced in released passes since the last release, in seconds,
// as the game clock counted it; and how many released passes that took.
double timeflow_game_seconds() noexcept;
uint32_t timeflow_passes() noexcept;

// Hair/ped cloth step time during released passes (10a): 1 = set it to the world's step
// when the engine's context differs, 0 = only log. Safe from any thread.
void timeflow_set_hair_fix(int mode) noexcept;
// During long exposures: freeze the player's own hair/clothes sims (hair != 0) and hold the
// player's car controls at their values from before photo mode opened (controls != 0).
void timeflow_set_freeze(int hair, int controls) noexcept;

// True while released passes are on (a capture or the pool guard is using them).
bool timeflow_released() noexcept;

// For the photo's metadata: stall rescues and shared-block waits during the last exposure.
uint32_t timeflow_rescues() noexcept;
uint32_t timeflow_block_waits() noexcept;

} // namespace game
