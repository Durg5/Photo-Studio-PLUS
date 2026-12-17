#pragma once

#include <cstdint>

namespace game {

// Hooks the game's call into the upscaler's per-frame evaluate, so a photo can ask for
// every frame to be treated as a camera cut (no temporal history). Each frame shown is then
// a single-frame upscale of its own sub-pixel sample, which is what lets several frames
// with the camera moved a fraction of a pixel join into one larger picture. Call once at
// load, after sites resolve; returns true when live.
bool upscaler_install() noexcept;

// Puts the import slot back if the fallback was used. Call at unload.
void upscaler_uninstall() noexcept;

// While on, every upscale evaluate is marked as a camera cut. Safe from any thread.
void upscaler_force_reset(bool on) noexcept;

// True when the hook is live (a photo can rely on history-free frames).
bool upscaler_live() noexcept;

// Upscale evaluates seen, and how many of them were forced to a camera cut.
uint32_t upscaler_dispatches() noexcept;
uint32_t upscaler_forced() noexcept;

} // namespace game
