#pragma once

#include "core/settings_table.hpp"

namespace core {

// The settings in use. They are read from PhotoStudioPlus.ini at load, followed while the
// game runs (saving the file is enough), and written back when changed from a menu. Reading
// one costs an atomic load, so callers ask each time instead of keeping a copy.

// Reads the file and starts following it. Call once, before anything reads a setting.
// A file left by another version is brought up to `version` first: the user's settings and
// lines stay, new settings are listed, and the old file is kept beside it as .ini.bak.
void settings_start(const char* version) noexcept;
// Writes what is still waiting and stops following the file.
void settings_stop() noexcept;

int setting(Setting s) noexcept;
inline bool setting_on(Setting s) noexcept { return setting(s) != 0; }

// Changes a setting now; the file is written a moment later on the settings thread.
// Any thread.
void setting_set(Setting s, int value) noexcept;

// One of the player's own looks (0 to 2), from PhotoStudioPlus-looks.ini beside the settings
// file; that file is written with examples when it is missing and followed like the other.
// Any thread. False while the look cannot be read without waiting: keep the last one.
bool own_look(int own, Look& out) noexcept;

} // namespace core
