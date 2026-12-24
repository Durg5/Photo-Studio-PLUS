#pragma once

namespace game {

// Holds the game's automatic exposure still while photo mode is open, so the scene does not
// brighten or darken by itself after the exposure slider moves. The game sets the values again
// every frame, so nothing has to be put back when photo mode closes.
// `[photo] hold_exposure` in PhotoStudioPlus.ini: default 1.
bool exposure_install() noexcept;

} // namespace game
