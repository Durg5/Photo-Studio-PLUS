#pragma once

#include "input/pad.hpp"

#include <cstdint>

// Observes photo mode's list as the game builds it.
//
// Every list, grid and table widget rebuilds itself through one shared base-class call
// (the "clear and refill" vfunc). This module hooks that call, does nothing to it, and
// records what it sees: which class refilled, how many children it ended up with, and
// which of those children are text widgets and which label keys they carry. The Studio's
// own rows are appended to that list through the list controller, and this module then
// serves their strings, reads their selection and acts on their left/right presses.

namespace studio {

// Places the observation hook. Logs and returns false when the site does not match this
// build; everything else keeps working.
bool menu_install() noexcept;

// Script fiber, about once a second: prints anything new the hook saw.
void menu_tick() noexcept;

// Photo camera thread, once a second while photo mode is open: list commands and label
// traffic for the Studio row.
void menu_report() noexcept;

// Photo camera thread, once per frame while photo mode is open. `pad` is this frame's
// controller snapshot and `cam_obj` the photo camera object. Reads which row is selected,
// acts on left/right while the Studio row holds the selection, and returns the physical
// inputs to hide from the game this frame (0 = none).
uint32_t menu_camera_frame(const input::Pad& pad, uintptr_t cam_obj) noexcept;

// True for the text keys this module serves itself (the Studio row's label and value).
// Any thread; read by the text resolver so those keys re-resolve when they change.
bool menu_is_our_key(uint32_t key) noexcept;

// Called by the text key store hook after each store: keeps the Studio row's own keys and
// records what the game writes into the bottom bar's texts. `wanted` is the key the game
// asked for, `result` the store's own result. Returns the result to pass on.
int32_t menu_key_store(void* dst, uint32_t before, uint32_t wanted, int32_t result) noexcept;

} // namespace studio
