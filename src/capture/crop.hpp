#pragma once

// Which part of a captured window is the game's picture. Pure arithmetic (tested offline).

#include <cmath>
#include <cstdlib>

namespace capture {

struct Rect {
    long left = 0, top = 0, right = 0, bottom = 0;
};

struct Crop {
    enum class Kind { Whole, Cut, Refused } kind = Kind::Whole;
    long x = 0, y = 0, w = 0, h = 0; // in photo pixels, for Cut
};

// `frame` is the window's visible frame and `client` its client area, both on the screen in
// real pixels; the photo is `w` x `h` and covers the frame (enlarged by super resolution).
//
// Only a window frame may be cut off: thin sides and bottom, a title bar at most on top.
// Anything bigger means the two rectangles are not in the same units (a client area scaled
// for the desktop's display scaling is the known case), and cutting would throw away
// picture. Then the photo stays whole: a visible title bar is the smaller fault.
inline Crop client_crop(const Rect& frame, const Rect& client, long w, long h) noexcept
{
    constexpr long kSide = 64, kTop = 200; // screen pixels; a 300 % desktop stays well below
    const long fw = frame.right - frame.left, fh = frame.bottom - frame.top;
    const long left = client.left - frame.left, right = frame.right - client.right;
    const long top = client.top - frame.top, bottom = frame.bottom - client.bottom;
    Crop c;
    // A borderless window on a scaled desktop: its size went through the scaling and back, and
    // rounding took a pixel off. There is no frame to cut.
    constexpr long kRounding = 2;
    if (std::labs(left) <= kRounding && std::labs(right) <= kRounding &&
        std::labs(top) <= kRounding && std::labs(bottom) <= kRounding)
        return c;
    c.kind = Crop::Kind::Refused;
    if (fw <= 0 || fh <= 0 || left < 0 || right < 0 || top < 0 || bottom < 0 || left > kSide ||
        right > kSide || bottom > kSide || top > kTop)
        return c;
    const double fx = static_cast<double>(w) / fw, fy = static_cast<double>(h) / fh;
    c.x = std::lround(left * fx);
    c.y = std::lround(top * fy);
    c.w = std::lround((client.right - client.left) * fx);
    c.h = std::lround((client.bottom - client.top) * fy);
    if (c.w > 16 && c.h > 16 && c.x + c.w <= w && c.y + c.h <= h)
        c.kind = Crop::Kind::Cut;
    return c;
}

} // namespace capture
