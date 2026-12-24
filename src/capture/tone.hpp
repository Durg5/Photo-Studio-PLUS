#pragma once

// Brightness maths for photos of an HDR picture. No system dependency.

#include "core/ini_text.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string_view>

namespace capture {

// The HDR switch in the runner's settings text; nothing when it is not there.
inline std::optional<bool> hdr_switch(std::string_view text) noexcept
{
    const auto raw = core::ini_get(text, "picture", "hdr");
    if (!raw)
        return std::nullopt;
    const auto n = core::ini_number(core::ini_trim(*raw));
    return n ? std::optional<bool>(*n != 0) : std::nullopt;
}

// Whether the picture is an HDR one. The desktop can be in HDR while the game is not, and then
// nothing in the picture is brighter than SDR white. `peak` is in units of SDR white.
inline bool hdr_picture(bool desktop_hdr, std::optional<bool> game_hdr, float peak) noexcept
{
    return desktop_hdr && (game_hdr.value_or(false) || peak > 1.25f);
}

// SDR white in the captured values (1.0 = 80 nits). `measured` comes from a white window
// captured the same way, which settles it; `reported` is what Windows says. With neither, a
// game that is not in HDR cannot be brighter than white, so its brightest value is the best
// guess. `bright` is in captured units.
inline float sdr_white(std::optional<float> measured, std::optional<float> reported,
                       std::optional<bool> game_hdr, float bright) noexcept
{
    if (measured && *measured > 0.5f && *measured < 130.0f)
        return *measured;
    if (reported)
        return *reported;
    return game_hdr.value_or(false) ? 1.0f : std::max(1.0f, bright);
}

// SMPTE ST 2084: nits to 0..1 and back.
inline float pq(float nits) noexcept
{
    const float y = std::pow(std::max(nits, 0.0f) / 10000.0f, 0.1593017578125f);
    return std::pow((0.8359375f + 18.8515625f * y) / (1.0f + 18.6875f * y), 78.84375f);
}
inline float pq_nits(float e) noexcept
{
    const float p = std::pow(std::max(e, 0.0f), 1.0f / 78.84375f);
    return 10000.0f * std::pow(std::max(p - 0.8359375f, 0.0f) / (18.8515625f - 18.6875f * p),
                               1.0f / 0.1593017578125f);
}

// Fits an HDR picture into SDR: the curve of ITU-R BT.2390, which leaves shadows and midtones
// alone and rolls the highlights off so the picture's peak lands on white. It is applied to a
// pixel's largest channel and scales all three, so bright colours keep their hue.
class HdrToSdr {
public:
    // `white_nits`: SDR white. `peak`: the picture's brightest, in units of SDR white.
    HdrToSdr(float white_nits, float peak) noexcept
    {
        const float src = pq(white_nits * std::max(peak, 1.0f));
        const float top = pq(white_nits) / src;
        const float knee = 1.5f * top - 0.5f;
        for (size_t i = 0; i < gain_.size(); ++i) {
            const float x = std::bit_cast<float>(kFirst + (static_cast<uint32_t>(i) << kShift));
            const float e = std::min(pq(x * white_nits) / src, 1.0f);
            float o = e;
            if (e > knee && knee < 1.0f) {
                const float t = (e - knee) / (1.0f - knee), t2 = t * t, t3 = t2 * t;
                o = (2 * t3 - 3 * t2 + 1) * knee + (t3 - 2 * t2 + t) * (1.0f - knee) +
                    (-2 * t3 + 3 * t2) * top;
            }
            gain_[i] = e > knee ? std::min(pq_nits(o * src) / (white_nits * x), 1.0f) : 1.0f;
        }
    }

    // What to multiply a pixel by, from its largest channel.
    float gain(float x) const noexcept
    {
        if (!(x > kLow))
            return 1.0f;
        const uint32_t at = std::bit_cast<uint32_t>(std::min(x, kHigh)) - kFirst;
        const size_t i = std::min<size_t>(at >> kShift, gain_.size() - 2);
        const float f = static_cast<float>(at - (static_cast<uint32_t>(i) << kShift)) / (1u << kShift);
        return gain_[i] + (gain_[i + 1] - gain_[i]) * f;
    }

private:
    // 128 steps an octave from 1/64 to 128 times white.
    static constexpr float kLow = 1.0f / 64.0f, kHigh = 127.99f;
    static constexpr uint32_t kShift = 16;
    static constexpr uint32_t kFirst = std::bit_cast<uint32_t>(kLow);
    std::array<float, 13 * 128 + 1> gain_{};
};

// Where white goes on the raw file's 0..1 scale so that a picture `peak` times as bright as
// white still fits. `usual` when there is room anyway.
inline float raw_white(float usual, float peak) noexcept
{
    return peak > 0.0f ? std::min(usual, 0.98f / std::min(peak, 16.0f)) : usual;
}

} // namespace capture
