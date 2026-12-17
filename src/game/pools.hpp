#pragma once

namespace game {

// Hooks the engine's pool constructor so the world's immutable-tree node pool (48-byte
// nodes, created once at startup from a named budget) gets more room. Photo mode holds
// the world, and while it is held those nodes are only allocated, never reclaimed, so
// moving the camera a lot fills the pool and the game stops on an assert. Only works if
// the plugin loads before the pool is created; logs which case it is.
bool pools_install() noexcept;

// Pool guard, called on the camera thread every photo camera frame. While the world is
// held the tree pool only fills (its nodes are given back when the world runs), so once
// it passes 70% the guard lets the world run a few passes at the slowest time scale -
// a fraction of a millisecond of game time, invisible - and the game reclaims the nodes
// itself. Skipped while a capture is using the released passes.
void pools_camera_frame() noexcept;

} // namespace game
