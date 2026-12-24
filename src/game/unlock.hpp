#pragma once

#include <vise.hpp>

namespace game {

// Opens photo mode wherever the player is in the story, cutscenes included. The game shuts
// it in two places: the pause menu greys the entry out, and the script that starts photo
// mode refuses while the "photo mode blocked" context is on. Where it does open, a cutscene
// gets a photo camera that cannot move, and some scenes narrow it. All of it is lifted here.
bool unlock_install() noexcept;

// Script fiber: takes the block off a game that was already running when the plugin loaded,
// and logs when the game would have shut photo mode and when a cutscene starts or ends.
void unlock_tick() noexcept;

// One log line with the game's own block state; any thread.
void unlock_report(const char* tag) noexcept;

// Shutdown: gives the game its block back.
void unlock_uninstall() noexcept;

} // namespace game
