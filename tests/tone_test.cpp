// Offline check of HDR detection and of fitting an HDR picture into SDR and RAW.
//   cl /std:c++20 /EHsc /W4 /I src tests/tone_test.cpp
#include "check.hpp"
#include "capture/tone.hpp"

using namespace capture;

int main()
{
    // The switch in the settings text.
    CHECK(hdr_switch("[picture]\r\nhdr = on\r\n") == std::optional(true));
    CHECK(hdr_switch("[picture]\nhdr = off\n") == std::optional(false));
    CHECK(hdr_switch("[other]\nhdr = on\n[picture]\nvsync = on\n") == std::nullopt);
    CHECK(hdr_switch("[picture]\nhdr = sideways\n") == std::nullopt);
    CHECK(hdr_switch("") == std::nullopt);

    // Which photos are HDR.
    CHECK(hdr_picture(true, true, 0.6f));   // both on, a dark scene
    CHECK(!hdr_picture(false, true, 3.0f)); // Windows shows it in SDR
    CHECK(!hdr_picture(true, false, 1.0f)); // SDR game on an HDR desktop
    CHECK(!hdr_picture(true, std::nullopt, 1.02f));
    CHECK(hdr_picture(true, std::nullopt, 2.0f)); // only an HDR game gets this bright

    // SDR white: what was measured, then what Windows says, then the picture itself.
    CHECK(sdr_white(2.0f, 1.0f, false, 2.0f) == 2.0f);
    CHECK(sdr_white(std::nullopt, 2.5f, false, 9.0f) == 2.5f);
    CHECK(sdr_white(0.0f, 2.5f, false, 9.0f) == 2.5f);
    CHECK(sdr_white(std::nullopt, std::nullopt, false, 2.0f) == 2.0f);
    CHECK(sdr_white(std::nullopt, std::nullopt, std::nullopt, 0.4f) == 1.0f);
    CHECK(sdr_white(std::nullopt, std::nullopt, true, 6.0f) == 1.0f);

    // PQ: 100 nits is 0.508, 10000 is 1, and back.
    CHECK(std::fabs(pq(100.0f) - 0.5081f) < 0.001f);
    CHECK(std::fabs(pq(10000.0f) - 1.0f) < 0.0001f);
    CHECK(std::fabs(pq_nits(pq(203.0f)) - 203.0f) < 0.5f);

    for (const float peak : {1.0f, 1.3f, 3.3f, 8.0f, 40.0f}) {
        const HdrToSdr f(200.0f, peak);
        CHECK(f.gain(0.0f) == 1.0f && f.gain(-1.0f) == 1.0f);
        CHECK(std::fabs(f.gain(0.18f) - 1.0f) < (peak < 10.0f ? 0.01f : 0.2f)); // midtones stay
        CHECK(std::fabs(f.gain(peak) * peak - 1.0f) < 0.01f); // the peak is white
        float last = 0.0f;
        for (float x = 0.001f; x < 100.0f; x *= 1.003f) {
            const float y = x * f.gain(x);
            CHECK(y >= last - 1e-4f); // brighter stays brighter
            CHECK(x > peak || y <= 1.005f);
            last = y;
        }
    }
    // Highlights of a daylight picture stay apart instead of all turning white.
    const HdrToSdr day(200.0f, 3.3f);
    CHECK(1.5f * day.gain(1.5f) < 0.96f && 2.0f * day.gain(2.0f) - 1.5f * day.gain(1.5f) > 0.03f);
    std::printf("0.5 %.3f  1 %.3f  1.5 %.3f  2 %.3f  3 %.3f\n", 0.5f * day.gain(0.5f), day.gain(1.0f),
                1.5f * day.gain(1.5f), 2 * day.gain(2.0f), 3 * day.gain(3.0f));

    // RAW: the usual place for white while there is room, lower when there is not.
    CHECK(raw_white(0.75f, 1.0f) == 0.75f && raw_white(0.75f, 0.0f) == 0.75f);
    CHECK(3.3f * raw_white(0.75f, 3.3f) < 1.0f);
    CHECK(raw_white(0.75f, 1000.0f) > 0.05f);
    std::puts(g_failed ? "FAILED" : "ok");
    return g_failed != 0;
}
