#pragma once

#include <vise.hpp>

namespace game {

// VISE writes "Outdated VISE" in a corner of the screen when a newer version is out, and
// photos are taken from the screen. Our fiber stands still while photo mode holds the world,
// so the notice cannot be taken off as photo mode opens: it goes 30 s after loading, once per
// game, and stays away until the next start. VISE's saved setting is not touched, and turning
// the notice on again in VISE's own menu wins. `[overlay] hide_vise_notice`: default 1.
// Script fiber, every tick.
void notice_tick(const vise::Host& host) noexcept;

} // namespace game
