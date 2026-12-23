// Offline check of the long lens limit: how the cap follows zoom and memory use.
#include "game/tele_limit.hpp"

#include <cstdio>
#include <limits>

using namespace game;

static int g_failed = 0;
static void check(bool ok, const char* what)
{
    std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
    g_failed += !ok;
}
static bool near_to(float a, float b) { return std::fabs(a - b) < 1e-3f * std::max(1.0f, b); }

static void run(TeleLimit& t, double used, float zoom, double seconds)
{
    for (double s = 0; s < seconds; s += 0.25)
        t.step(used, zoom, 0.25);
}

int main()
{
    // The cap itself. 4.6 degrees against the 51.28 degree reference is about 12x.
    const double rad = 3.14159265358979 / 180.0;
    const float zoom300 = static_cast<float>(std::tan(25.64 * rad) / std::tan(2.29 * rad));
    check(zoom300 > 11.5f && zoom300 < 12.5f, "a 300 mm lens asks for about 12x");
    const float area = zoom300 * zoom300;
    check(near_to(std::sqrt(area * tele_factor(area, 6.0f)), 6.0f), "300 mm is capped at 6x");
    check(tele_factor(36.0f, 6.0f) == 1.0f && tele_factor(1.27f, 6.0f) == 1.0f,
          "at or below the limit nothing changes");
    check(tele_factor(area, 0.0f) == 1.0f, "limit 0 is off");
    const float once = area * tele_factor(area, 6.0f);
    check(near_to(once * tele_factor(once, 6.0f), once), "applying the cap twice is the same as once");
    const float inf = std::numeric_limits<float>::infinity(), nan = std::nanf("");
    check(tele_factor(inf, 6.0f) == 1.0f && tele_factor(nan, 6.0f) == 1.0f &&
              tele_factor(-1.0f, 6.0f) == 1.0f,
          "unusable numbers are left alone");

    TeleLimit t;
    t.reset(6.0f);
    run(t, 0.88, 12.0f, 60);
    check(t.limit == 6.0f, "normal memory use keeps the ceiling");
    run(t, -1.0, 12.0f, 60);
    check(t.limit == 6.0f, "unknown memory use keeps the ceiling");
    run(t, 0.97, 1.3f, 60);
    check(t.limit == 6.0f, "a normal lens is never blamed for full memory");
    run(t, 0.97, 12.0f, 1.0);
    check(t.limit < 6.0f && t.limit > 2.0f, "full memory tightens gradually");
    run(t, 0.97, 12.0f, 60);
    check(near_to(t.limit, TeleLimit::kFloor), "and stops at the floor");
    run(t, 0.91, 12.0f, 60);
    run(t, 0.85, 12.0f, 60);
    check(near_to(t.limit, TeleLimit::kFloor), "the limit holds while the same shot is framed");
    run(t, 0.85, 1.5f, 0.25);
    check(t.limit == 6.0f, "zooming out lifts it");
    run(t, 0.97, 12.0f, 60);
    run(t, 0.70, 12.0f, 5);
    check(t.limit > TeleLimit::kFloor && t.limit < 6.0f, "plenty of free memory relaxes slowly");
    run(t, 0.70, 12.0f, 60);
    check(t.limit == 6.0f, "up to the ceiling and no further");
    t.reset(6.0f);
    t.step(0.97, 3.0f, 0.25);
    check(t.limit < 3.0f, "tightening starts from what the view asks for");

    // Both memories: the card, and the game's own fixed amount.
    check(memory_share(0.60, 0.99, true) == 1.0, "the game running short counts as full");
    check(memory_share(-1.0, -1.0, true) == 1.0, "also when nothing else is known");
    check(memory_share(0.97, 0.50, false) == 0.97, "a full card still counts");
    check(memory_share(-1.0, -1.0, false) < 0.0, "nothing known stays unknown");
    t.reset(6.0f);
    run(t, memory_share(0.60, 0.99, false), 12.0f, 60);
    check(t.limit == 6.0f, "the game's memory being nearly full alone does not tighten");
    run(t, memory_share(0.60, 0.99, true), 12.0f, 60);
    check(near_to(t.limit, TeleLimit::kFloor), "running short tightens");
    run(t, memory_share(0.60, 0.98, false), 12.0f, 60);
    check(near_to(t.limit, TeleLimit::kFloor), "and does not pump back while it is nearly full");
    run(t, memory_share(0.60, 0.98, false), 1.5f, 0.25);
    check(t.limit == 6.0f, "zooming out still lifts it");

    t.reset(0.0f);
    run(t, 0.99, 12.0f, 60);
    check(t.limit == 0.0f, "off stays off");
    t.reset(1.0f);
    run(t, 0.99, 12.0f, 60);
    check(t.limit == 1.0f, "a ceiling below the floor wins");

    std::printf("%s\n", g_failed ? "FAILED" : "PASS");
    return g_failed ? 1 : 0;
}
