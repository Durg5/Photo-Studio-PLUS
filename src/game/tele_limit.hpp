#pragma once

// How far a long lens may raise the detail the game streams in. Pure logic with no game
// dependencies (tested offline in tests/tele_limit_test.cpp).
//
// "Zoom" here is linear: 1 is the game's reference field of view, 2 is twice as close. The
// game scales the squared distances it streams textures at by zoom squared, without an upper
// bound, so a very long lens asks for full detail in everything for kilometres.

#include <algorithm>
#include <cmath>

namespace game {

// How full the memory is, 0..1 (negative = unknown), from the two places it can run out: the
// graphics card, and the game's own texture memory, which has a fixed size whatever the card.
// The game's is kept nearly full on purpose, so a high share there only stops the limit from
// relaxing; it counts as full once the game itself reports that something did not fit.
inline double memory_share(double card, double pool, bool pool_short) noexcept
{
    constexpr double kPoolHold = 0.85; // between TeleLimit::kRelaxBelow and kResetBelow
    if (pool_short)
        return 1.0;
    return std::max(card, std::min(pool, kPoolHold));
}

struct TeleLimit {
    static constexpr float kFloor = 2.0f;        // memory pressure never goes below this zoom
    static constexpr double kTightenAt = 0.93;   // share of the video memory budget in use
    static constexpr double kResetBelow = 0.90;  // once the view no longer needs the limit
    static constexpr double kRelaxBelow = 0.80;  // plenty free: detail may come back in view
    static constexpr double kTightenSeconds = 1.5; // time constants
    static constexpr double kRelaxSeconds = 8.0;

    float ceiling = 0.0f; // 0 = off
    float limit = 0.0f;

    void reset(float new_ceiling) noexcept
    {
        ceiling = new_ceiling > 0.0f ? std::max(new_ceiling, 1.0f) : 0.0f;
        limit = ceiling;
    }

    // `used`: share of the memory budget in use, negative when unknown (the limit then stays).
    // `zoom`: what the view asks for now. Between the thresholds the limit holds still, so
    // the picture does not pump between sharp and soft while it is being framed.
    void step(double used, float zoom, double dt) noexcept
    {
        if (ceiling <= 0.0f || !(used >= 0.0) || !(dt > 0.0) || !std::isfinite(zoom))
            return;
        const float floor = std::min(kFloor, ceiling);
        if (used > kTightenAt) {
            if (zoom <= floor)
                return; // the lens is not what fills the memory
            const float from = std::min(limit, zoom);
            limit = std::max(floor, from * static_cast<float>(std::exp(-dt / kTightenSeconds)));
        } else if (used < kResetBelow && zoom <= limit) {
            limit = ceiling;
        } else if (used < kRelaxBelow) {
            limit = std::min(ceiling, limit * static_cast<float>(std::exp(dt / kRelaxSeconds)));
        }
    }
};

// Factor (0..1] for the view's area scale so that its zoom does not exceed `limit`.
// 1 when nothing is to be done, also for unusable numbers.
inline float tele_factor(float area_scale, float limit) noexcept
{
    if (!(limit > 0.0f) || !std::isfinite(area_scale) || area_scale <= 0.0f)
        return 1.0f;
    const float most = limit * limit;
    return area_scale > most ? most / area_scale : 1.0f;
}

} // namespace game
