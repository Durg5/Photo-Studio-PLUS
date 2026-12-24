// Offline check of the photo looks: what they do to the game's grading values, and the
// player's own looks file.
//   cl /std:c++20 /EHsc /W4 /I src tests/looks_test.cpp
#include "check.hpp"
#include "core/looks.hpp"

#include <cmath>
#include <cstdio>

using namespace core;

static bool near(float a, float b) { return std::fabs(a - b) < 1e-4f; }

int main()
{
    constexpr size_t kAll = kGradeFirst, kShadows = kAll + kGradeBlock, kHigh = kAll + 3 * kGradeBlock;

    // No grade in the scene: whatever is left in the values does not count.
    float v[kGradeCount + 1];
    std::fill(v, v + kGradeCount + 1, 7.0f);
    v[0] = 0;
    look_apply(v, kLooks[8], 1.0f); // black and white
    CHECK(v[0] == 1.0f && near(v[1], 0.02f) && v[2] == 1.0f && v[3] == 4.0f);
    CHECK(v[kAll + 15] == 0.0f && near(v[kAll + 19], 1.08f) && near(v[kAll + 20], 0.18f));
    CHECK(v[kAll] == 0.0f && v[kAll + 4] == 1.0f && v[kShadows + 8] == 1.0f && v[kHigh + 20] == 0.18f);
    CHECK(v[kGradeCount] == 7.0f); // nothing beyond the last value

    // The scene's own grade stays under the look.
    std::fill(v, v + kGradeCount, 1.0f);
    v[1] = 0.05f;
    v[kAll + 15] = 0.5f;
    v[kShadows + 10] = 2.0f;
    look_apply(v, kLooks[3], 1.0f); // teal and orange
    CHECK(near(v[1], 0.05f) && near(v[kAll + 15], 0.5f * 1.08f));
    CHECK(near(v[kShadows + 10], 2.0f * 1.16f) && near(v[kHigh + 8], 1.10f));

    // Strength.
    std::fill(v, v + kGradeCount, 0.0f);
    look_apply(v, kLooks[8], 0.0f);
    CHECK(v[0] == 0.0f);
    look_apply(v, kLooks[8], 0.5f);
    CHECK(near(v[kAll + 15], 0.5f) && near(v[kAll + 19], 1.04f));

    // Every look keeps sane values, and has a name.
    for (int n = 0; n < kBuiltInLooks; ++n) {
        std::fill(v, v + kGradeCount, 0.0f);
        look_apply(v, kLooks[n], 1.0f);
        for (size_t i = 0; i < kGradeCount; ++i)
            CHECK(std::isfinite(v[i]) && v[i] >= 0.0f && v[i] <= 4.0f);
        CHECK(!look_name(n).empty());
    }
    CHECK(look_name(kBuiltInLooks) == "My Look 1" && look_name(kLookCount - 1) == "My Look 3");
    const Rgb same = look_preview({0.3f, 0.5f, 0.7f}, kLooks[0], 1.0f);
    CHECK(near(same.r, 0.3f) && near(same.g, 0.5f) && near(same.b, 0.7f));
    const Rgb grey = look_preview({0.9f, 0.4f, 0.2f}, kLooks[8], 1.0f);
    CHECK(near(grey.r, grey.g) && near(grey.g, grey.b));

    // The player's own looks.
    const char* bad = nullptr;
    for (int i = 0; i < kOwnLooks; ++i)
        (void)look_parse(kLooksFile, i, &bad);
    CHECK(!bad);
    const Look mine = look_parse(kLooksFile, 0);
    CHECK(near(mine.saturation, 0.9f) && near(mine.tint.b, 0.94f) && near(mine.shadows.r, 0.92f) &&
          near(mine.fade, 0.002f));
    const Look odd = look_parse("[my look 2]\ntint=100, 90,80\nshadows=50\ncontrast=999\nfade=x\nmidtones=1 2", 1, &bad);
    CHECK(bad && near(odd.tint.g, 0.9f) && near(odd.shadows.b, 0.5f) && near(odd.contrast, 3.0f));
    CHECK(odd.fade == 0.0f && odd.midtones.g == 1.0f && odd.saturation == 1.0f);
    CHECK(look_parse("", 2).contrast == 1.0f);

    std::printf(g_failed ? "%d checks failed\n" : "looks: all checks passed\n", g_failed);
    return g_failed != 0;
}
