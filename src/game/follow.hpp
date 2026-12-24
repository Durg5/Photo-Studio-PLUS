#pragma once

#include <vise.hpp>

#include <cstdint>

namespace game {

// The player's ride for long exposures: the vehicle they are using, or the player on foot.
// Its pose is read straight from the entity object on the camera thread every frame, so a
// camera following it moves exactly with it and the entity stays sharp while the world
// around it blurs.

// Script fiber, every tick: finds the target and checks where its pose lives in the object.
void follow_tick(const vise::Host& host) noexcept;

struct FollowPose {
    double pos[3];
    double right[3], fwd[3], up[3];
    bool rotation = false; // false: position only (the basis could not be located)
};

// Camera thread: the target's pose now. False when there is no usable target.
bool follow_read(FollowPose& out) noexcept;

// Any thread: true when the last resolved follow target was the player's vehicle (the
// player was in one). Long exposures are refused in that state for now - see the capture
// notes; the value is only refreshed outside photo mode, which is exactly when it matters
// because the player cannot change vehicle while photo mode is open.
bool follow_in_vehicle() noexcept;

// Any thread, refreshed outside photo mode: the player's person object, and the control-
// property object of the vehicle they drive (0 on foot or when unknown).
uintptr_t follow_player_ped() noexcept;
uintptr_t follow_vehicle_ctrl() noexcept;
// Likewise its gearbox state, 0 when it has none.
uintptr_t follow_vehicle_gearbox() noexcept;

} // namespace game
