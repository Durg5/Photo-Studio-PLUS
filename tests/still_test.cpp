// Offline check of "the screen has stopped changing".
//   cl /std:c++20 /EHsc /W4 /I src tests/still_test.cpp
#include "check.hpp"
#include "capture/still.hpp"

using capture::StillPicture;

static constexpr int64_t kMs = 10'000;

// First time (ms) a 60 fps recording counts as still. `menu(ms)` = how opaque the menu is.
template <class F>
static int still_at(F menu, float noise = 0.0f)
{
    StillPicture s;
    for (int f = 0; f < 120; ++f) {
        const int ms = f * 1000 / 60;
        std::vector<float> cells(StillPicture::kCols * StillPicture::kRows, 0.30f);
        for (size_t i = 0; i < cells.size(); ++i) {
            if (i % StillPicture::kCols < 16)
                cells[i] += (0.02f - cells[i]) * menu(ms); // a dark panel at the left
            cells[i] *= 1.0f + noise * ((i * 7 + f * 13) % 3 - 1.0f);
        }
        if (s.add(cells, ms * kMs))
            return ms;
    }
    return -1;
}

int main()
{
    const auto fade = [](int from, int length) {
        return [=](int ms) { return ms < from ? 0.8f : ms > from + length ? 0.0f : 0.8f * (1.0f - float(ms - from) / length); };
    };
    const int none = still_at([](int) { return 0.0f; });
    CHECK(none >= 100 && none <= 120);
    CHECK(still_at(fade(0, 200)) >= 200);
    CHECK(still_at(fade(50, 300)) >= 330);
    CHECK(still_at([](int) { return 0.0f; }, 0.01f) == none); // render noise
    CHECK(still_at([](int ms) { return ms / 10 % 2 ? 0.5f : 0.0f; }) == -1);
    StillPicture black;
    const std::vector<float> dark(StillPicture::kCols * StillPicture::kRows, 0.0f);
    CHECK(!black.add(dark, 0) && !black.add(dark, 500 * kMs));

    // The first pictures after the release still show the framed moment.
    for (const float noise : {0.0f, 0.02f, 0.10f}) {
        capture::PictureMoved p;
        const auto at = [&](int f, int shift) {
            std::vector<float> c(StillPicture::kCols * StillPicture::kRows, 0.30f);
            for (size_t i = 0; i < c.size(); ++i) {
                const size_t x = i % StillPicture::kCols;
                if (i / StillPicture::kCols < 14 && (x + shift) % 9 < 3)
                    c[i] = 0.12f; // the wall going by behind the car
                c[i] *= 1.0f + noise * ((i * 7 + f * 13) % 3 - 1.0f);
            }
            return c;
        };
        for (int f = 0; f < 3; ++f) p.held(at(f, 0));
        for (int f = 3; f < 9; ++f) CHECK(!p.moved(at(f, 0)));
        CHECK(p.moved(at(9, 2)) && p.moved(at(10, 4)));
        CHECK(!p.moved({}));
    }
    CHECK(!capture::PictureMoved{}.moved(dark));

    std::printf(g_failed ? "%d checks failed\n" : "still: all checks passed\n", g_failed);
    return g_failed != 0;
}
