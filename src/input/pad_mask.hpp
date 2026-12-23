#pragma once

#include "input/pad.hpp"

#include <cstdint>

namespace input {

// Hides the buttons the Studio camera uses from the game's control layer while the
// Studio camera is on, so photo mode's menu does not react to them too.
//
// Every game control resolves to a pad binding through one function. We learn which
// bindings belong to which physical inputs by watching the controller: when a button is
// pressed (or a stick or trigger is pushed), the controls that read non-zero right then
// belong to it. While masking, controls whose binding belongs to a masked input resolve
// to nothing and read as zero.

// Places the hook. False (logged) when the site does not match this build.
bool pad_mask_install() noexcept;

// Physical inputs, as bits: the XInput buttons (low 16), then the analog ones.
inline constexpr uint32_t kInLT = 1u << 16, kInRT = 1u << 17, kInLStick = 1u << 18,
                          kInRStick = 1u << 19;
inline constexpr uint32_t kHideCamera = 0x0040u /*L3*/ | 0x0080u /*R3*/ | kInLT | kInRT |
                                        kInLStick | kInRStick;
inline constexpr uint32_t kHideDpad = 0x000Fu;
inline constexpr uint32_t kHideBumpers = 0x0300u;
inline constexpr uint32_t kHideAll = 1u << 31; // every control, whatever it is bound to

// Camera thread, once per frame, with the frame's controller snapshot.
// `hide` = the inputs to hide from the game this frame (0 = none).
void pad_mask_frame(const Pad& pad, uint32_t hide) noexcept;

} // namespace input
