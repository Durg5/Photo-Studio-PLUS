#pragma once

#include "game/sites.hpp"

#include <cstdint>

namespace game {

// Result of checking every site once at load. A zero address = unavailable.
struct Resolved {
    bool cam_update = false;
    bool cam_collision = false;
    bool time_module = false;
    bool screenshot = false;
    bool screenshot_worker = false;

    uintptr_t thread_count = 0; // u16
    uintptr_t thread_array = 0; // void** (pointer to the array pointer)
    uintptr_t held_latch = 0;   // u8
    uintptr_t pause_mirror = 0; // u8
    uintptr_t pause_bits = 0;   // u8
    uintptr_t pause_flag = 0;   // u8 (source of the mirror)
    uintptr_t pause_latch_set = 0;
    uintptr_t pause_latch_clear = 0;
    uintptr_t time_scale = 0;   // f32[7]
    uintptr_t time_scale_lock = 0;
    uintptr_t main_clock = 0;   // clock block, f32 dt s at +0x0C
    uintptr_t render_clock = 0; // clock block, f32 dt s at +0x0C
    uintptr_t photo_state = 0;  // void** (slot holding the photo state object)
    uintptr_t mission_state = 0;         // void**
    uintptr_t feature_locks = 0;         // void**
    uintptr_t context_on_groups = 0;     // u32
    uintptr_t context_on = 0;            // void**
    uintptr_t context_calls_groups = 0;  // u32
    uintptr_t context_calls = 0;         // void**
    uintptr_t cutscene = 0;              // u32 id, 0 = none
    uintptr_t photo_request = 0;         // u8 bits
};

// Checks all sites against the bound image and logs each result.
// Returns the number of sites that failed.
int resolve_all(Resolved& out) noexcept;

const Resolved& resolved() noexcept;

} // namespace game
