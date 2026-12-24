// Offline check of the held exposure.
//   cl /std:c++20 /EHsc /W4 /I src tests/exposure_test.cpp
#include "check.hpp"
#include "game/exposure_hold.hpp"

#include <algorithm>

using game::ExposureHold;

// The game's side: meter, add the bias, clamp to the range, before and after.
static float shown(float metered, float bias, ExposureHold::Range r)
{
    return std::clamp(std::clamp(metered, r.min, r.max) + bias, r.min, r.max);
}
static bool near(float a, float b) { return std::fabs(a - b) < 0.003f; }

int main()
{
    const ExposureHold::Range game{-4.0f, 6.0f};
    ExposureHold h;
    auto r = h.frame(1.5f, 0.0f, game, 1000);
    CHECK(r && r->min < r->max);
    // The scene gets darker or brighter: the picture stays.
    CHECK(near(shown(-3.0f, 0.0f, *r), 1.5f));
    CHECK(near(shown(5.0f, 0.0f, *r), 1.5f));
    // A later reading does not move it.
    r = h.frame(3.0f, 0.0f, game, 1016);
    CHECK(near(shown(3.0f, 0.0f, *r), 1.5f));
    // What the game adds on purpose does, both ways.
    r = h.frame(1.5f, 0.75f, game, 1032);
    CHECK(near(shown(0.0f, 0.75f, *r), 2.25f));
    r = h.frame(1.5f, -2.0f, game, 1048);
    CHECK(near(shown(4.0f, -2.0f, *r), -0.5f));
    // A short gap keeps the value, a new session takes its own.
    r = h.frame(4.0f, 0.0f, game, 2000);
    CHECK(near(shown(4.0f, 0.0f, *r), 1.5f));
    r = h.frame(4.0f, 0.0f, game, 9000);
    CHECK(near(shown(0.0f, 0.0f, *r), 4.0f));
    // A bias already there when photo mode opens is not added twice.
    h.release();
    r = h.frame(2.0f, 0.5f, game, 9016);
    CHECK(near(shown(-1.0f, 0.5f, *r), 2.0f));
    // Values that are not an exposure are not taken.
    h.release();
    CHECK(!h.frame(NAN, 0.0f, game, 9032));
    CHECK(!h.frame(20.0f, 0.0f, game, 9032));
    CHECK(!h.frame(1.0f, 0.0f, {2.0f, 2.0f}, 9032));
    CHECK(!h.frame(1.0f, INFINITY, game, 9032));
    CHECK(!h.held());
    std::puts(g_failed ? "FAILED" : "ok");
    return g_failed != 0;
}
