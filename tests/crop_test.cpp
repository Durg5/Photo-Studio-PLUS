// Offline check of the cut from a captured window to the game's picture.
//   cl /std:c++20 /EHsc /W4 /I src tests/crop_test.cpp
#include "check.hpp"
#include <initializer_list>
#include "capture/crop.hpp"

using capture::client_crop;
using Kind = capture::Crop::Kind;

int main()
{
    const capture::Rect uhd{0, 0, 3840, 2160};
    // Borderless or fullscreen: nothing to cut, at any super resolution.
    for (long f : {1, 2, 3, 4})
        CHECK(client_crop(uhd, uhd, 3840 * f, 2160 * f).kind == Kind::Whole);

    // The reported fault: the client area scaled down by the desktop's display scaling while
    // the frame is in real pixels. It must never be cut, whatever the scaling.
    for (int pct : {125, 150, 175, 200, 225, 250, 300})
        for (capture::Rect full : {uhd, capture::Rect{0, 0, 2560, 1440}, capture::Rect{0, 0, 1920, 1080}})
            for (long f : {1, 2, 4}) {
                const capture::Rect scaled{0, 0, (full.right * 100 + pct / 2) / pct,
                                           (full.bottom * 100 + pct / 2) / pct};
                CHECK(client_crop(full, scaled, full.right * f, full.bottom * f).kind == Kind::Refused);
            }
    const capture::Rect reported{0, 0, 2194, 1234};
    CHECK(client_crop(uhd, reported, 3840, 2160).kind == Kind::Refused);

    // The same window measured right but for rounding: 2194 x 1234 at 175 % is 3839.5 x 2159.5.
    for (long f : {1, 2, 4}) {
        CHECK(client_crop(uhd, {0, 0, 3839, 2159}, 3840 * f, 2160 * f).kind == Kind::Whole);
        CHECK(client_crop({3840, 0, 7680, 2160}, {3839, 0, 7679, 2160}, 3840 * f, 2160 * f).kind == Kind::Whole);
    }

    // On a second display, where a scaled origin moves as well.
    CHECK(client_crop({3840, 0, 7680, 2160}, {2194, 0, 4388, 1234}, 3840, 2160).kind == Kind::Refused);

    // A real title bar at 100 % and 175 % scaling, and with 2x super resolution.
    auto c = client_crop({100, 100, 2022, 1212}, {101, 131, 2021, 1211}, 1922, 1112);
    CHECK(c.kind == Kind::Cut && c.x == 1 && c.y == 31 && c.w == 1920 && c.h == 1080);
    c = client_crop({100, 100, 2664, 1597}, {102, 155, 2662, 1595}, 2564, 1497);
    CHECK(c.kind == Kind::Cut && c.x == 2 && c.y == 55 && c.w == 2560 && c.h == 1440);
    c = client_crop({100, 100, 2022, 1212}, {101, 131, 2021, 1211}, 3844, 2224);
    CHECK(c.kind == Kind::Cut && c.x == 2 && c.y == 62 && c.w == 3840 && c.h == 2160);

    CHECK(client_crop({}, {0, 0, 10, 10}, 100, 100).kind == Kind::Refused);
    if (!g_failed)
        std::puts("crop: ok");
    return g_failed;
}
