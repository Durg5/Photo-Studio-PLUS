#pragma once

namespace capture {

// Hooks the game's platform screenshot call, which photo mode's shutter reaches.
// Each shutter press saves the next game frame as a PNG (see grab.hpp).
bool shutter_install() noexcept;

} // namespace capture
