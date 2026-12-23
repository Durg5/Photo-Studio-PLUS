#pragma once

#include "input/pad.hpp"

namespace input {

// The controller as the game itself sees it. Everything that can play the game arrives
// here already translated: Xbox and PlayStation controllers, and the keyboard and mouse
// with the player's own bindings. Read before the control layer that pad_mask hides
// inputs from, so hiding a button from photo mode never hides it from the Studio.

// Places the hook. False (logged) when a site does not match this build.
bool game_pad_install() noexcept;

struct GamePadStatus {
    bool installed = false;
    int slot = -1;        // the controller slot being read
    bool updating = false; // the game refreshed that slot recently
};

// Camera thread, every photo mode camera frame: whether the settings overlay is open. While
// it is, the whole controller is taken out of the game's own controller state, so no menu of the
// game sees them; game_pad_take still reports them.
void game_pad_overlay(bool open) noexcept;

// Takes the active controller's state (one reader: the camera thread).
Pad game_pad_take(GamePadStatus& status) noexcept;

} // namespace input
