#pragma once

// Photo looks: colour grades laid over photo mode's picture. A look changes the values the
// game's own grading step reads, so photo mode's own sliders keep working on top of it.
// No system dependency.

#include "core/ini_text.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

namespace core {

struct Rgb {
    float r = 1, g = 1, b = 1;
};

struct Look {
    const char* name = "";
    float saturation = 1, contrast = 1, brightness = 1;
    float fade = 0; // lifts black, in linear light
    Rgb tint{}, shadows{}, midtones{}, highlights{};
};

inline constexpr Look kLooks[] = {
    {"Off"},
    {"Warm Film", 0.92f, 1.06f, 1.02f, 0.0020f, {1.05f, 1.00f, 0.92f}, {1.00f, 0.98f, 1.04f}, {}, {1.06f, 1.00f, 0.90f}},
    {"Cool Film", 0.88f, 1.08f, 1.00f, 0.0020f, {0.95f, 1.00f, 1.07f}, {0.92f, 1.00f, 1.12f}, {}, {1.02f, 1.00f, 0.98f}},
    {"Teal and Orange", 1.08f, 1.10f, 1.00f, 0.0f, {}, {0.80f, 1.03f, 1.16f}, {1.06f, 0.99f, 0.93f}, {1.10f, 1.00f, 0.86f}},
    {"Golden Hour", 1.06f, 1.02f, 1.04f, 0.0010f, {1.10f, 1.00f, 0.84f}, {1.02f, 0.97f, 0.98f}, {}, {1.08f, 1.01f, 0.86f}},
    {"Neon Night", 1.22f, 1.10f, 1.00f, 0.0f, {1.03f, 0.95f, 1.09f}, {0.94f, 0.92f, 1.22f}, {}, {1.08f, 0.95f, 1.06f}},
    {"Vivid", 1.24f, 1.12f, 1.02f},
    {"Faded", 0.76f, 0.88f, 1.05f, 0.0060f, {1.02f, 1.00f, 0.97f}},
    {"Black and White", 0.0f, 1.08f, 1.02f},
    {"Noir", 0.0f, 1.32f, 0.94f},
};
inline constexpr int kBuiltInLooks = static_cast<int>(std::size(kLooks));
inline constexpr int kOwnLooks = 3; // read from the looks file
inline constexpr int kLookCount = kBuiltInLooks + kOwnLooks;

inline std::string look_name(int n)
{
    if (n >= 0 && n < kBuiltInLooks)
        return kLooks[n].name;
    return "My Look " + std::to_string(std::clamp(n - kBuiltInLooks, 0, kOwnLooks - 1) + 1);
}

// The game's grading values, in its own order: a switch, where shadows and highlights begin,
// then four blocks (everything, shadows, midtones, highlights) of offset, gamma, gain,
// saturation and contrast (r, g, b, all) and the contrast's middle grey.
inline constexpr size_t kGradeCount = 88;
inline constexpr size_t kGradeBlock = 21;
inline constexpr size_t kGradeFirst = 4;

inline void look_apply(float* v, const Look& k, float strength) noexcept
{
    const float s = std::clamp(strength, 0.0f, 1.0f);
    if (s <= 0.0f)
        return;
    if (!(v[0] > 0.0f)) { // the scene has no grade of its own: start from one that does nothing
        v[1] = 0.02f, v[2] = 1.0f, v[3] = 4.0f;
        for (size_t b = 0; b < 4; ++b) {
            float* p = v + kGradeFirst + b * kGradeBlock;
            std::fill(p, p + 4, 0.0f);
            std::fill(p + 4, p + 20, 1.0f);
            p[20] = 0.18f;
        }
        v[0] = 1.0f;
    }
    const auto part = [s](float m) { return 1.0f + (m - 1.0f) * s; };
    const auto block = [&](size_t b) { return v + kGradeFirst + b * kGradeBlock; };
    const auto gain = [&](size_t b, const Rgb& c) {
        float* p = block(b) + 8;
        p[0] *= part(c.r), p[1] *= part(c.g), p[2] *= part(c.b);
    };
    float* all = block(0);
    all[3] += k.fade * s;
    all[11] *= part(k.brightness);
    all[15] *= part(k.saturation);
    all[19] *= part(k.contrast);
    gain(0, k.tint);
    gain(1, k.shadows);
    gain(2, k.midtones);
    gain(3, k.highlights);
}

// Roughly what a look does to one colour (0 to 1, as on screen), for the menu's swatches.
inline Rgb look_preview(Rgb c, const Look& k, float strength) noexcept
{
    const float s = std::clamp(strength, 0.0f, 1.0f);
    const auto part = [s](float m) { return 1.0f + (m - 1.0f) * s; };
    const float grey = 0.2126f * c.r + 0.7152f * c.g + 0.0722f * c.b;
    const Rgb& zone = grey < 0.25f ? k.shadows : grey > 0.75f ? k.highlights : k.midtones;
    const auto one = [&](float x, float tint, float z) {
        x = grey + (x - grey) * part(k.saturation);
        x = 0.46f + (x - 0.46f) * part(k.contrast);
        // Gains act on linear light; their square root is close enough on screen values.
        const float g = part(tint) * part(z) * part(k.brightness);
        return std::clamp(x * (1.0f + (g - 1.0f) * 0.5f) + k.fade * s * 12.0f, 0.0f, 1.0f);
    };
    return {one(c.r, k.tint.r, zone.r), one(c.g, k.tint.g, zone.g), one(c.b, k.tint.b, zone.b)};
}

// Up to three whole numbers in percent; one number counts for all three.
inline std::optional<Rgb> look_percents(std::string_view text) noexcept
{
    float v[3] = {};
    int n = 0;
    while (true) {
        while (!text.empty() && (text.front() == ' ' || text.front() == ',' || text.front() == '\t'))
            text.remove_prefix(1);
        if (text.empty())
            break;
        const size_t end = std::min(text.find_first_of(" ,\t"), text.size());
        const auto one = ini_number(text.substr(0, end));
        if (!one || n == 3)
            return std::nullopt;
        v[n++] = static_cast<float>(std::clamp(*one, 0, 300)) / 100.0f;
        text.remove_prefix(end);
    }
    if (n == 1)
        return Rgb{v[0], v[0], v[0]};
    if (n == 3)
        return Rgb{v[0], v[1], v[2]};
    return std::nullopt;
}

// One of the player's own looks (0 to 2) from the looks file. A line that is missing or makes
// no sense leaves its value neutral; `bad` then names it.
inline Look look_parse(std::string_view text, int own, const char** bad = nullptr)
{
    Look k;
    const std::string section = "my look " + std::to_string(own + 1);
    const auto take = [&](const char* key, auto&& set) {
        const auto raw = ini_get(text, section, key);
        if (!raw || raw->empty())
            return;
        if (const auto v = look_percents(*raw))
            set(*v);
        else if (bad)
            *bad = key;
    };
    take("saturation", [&](const Rgb& v) { k.saturation = v.r; });
    take("contrast", [&](const Rgb& v) { k.contrast = v.r; });
    take("brightness", [&](const Rgb& v) { k.brightness = v.r; });
    take("fade", [&](const Rgb& v) { k.fade = std::min(v.r, 1.0f) * 0.02f; });
    take("tint", [&](const Rgb& v) { k.tint = v; });
    take("shadows", [&](const Rgb& v) { k.shadows = v; });
    take("midtones", [&](const Rgb& v) { k.midtones = v; });
    take("highlights", [&](const Rgb& v) { k.highlights = v; });
    return k;
}

inline constexpr const char* kLooksFile =
    "; Your own photo looks. Pick My Look 1, 2 or 3 in the settings menu's Look row, then edit\r\n"
    "; this file while the game runs: save it, and the picture follows within a second.\r\n"
    ";\r\n"
    "; All values are percent. 100 changes nothing, except fade, where 0 does. 300 is the most.\r\n"
    ";   saturation 0 is black and white      contrast, brightness as they say\r\n"
    ";   fade lifts black, like an old print\r\n"
    ";   tint, shadows, midtones, highlights: red green blue\r\n"
    "\r\n"
    "[my look 1]\r\nsaturation=90\r\ncontrast=108\r\nbrightness=100\r\nfade=10\r\n"
    "tint=104 100 94\r\nshadows=92 100 110\r\nmidtones=100 100 100\r\nhighlights=106 100 92\r\n"
    "\r\n"
    "[my look 2]\r\nsaturation=115\r\ncontrast=112\r\nbrightness=100\r\nfade=0\r\n"
    "tint=100 100 100\r\nshadows=100 94 112\r\nmidtones=100 100 100\r\nhighlights=100 100 100\r\n"
    "\r\n"
    "[my look 3]\r\nsaturation=0\r\ncontrast=110\r\nbrightness=102\r\nfade=15\r\n"
    "tint=106 100 90\r\nshadows=100 100 100\r\nmidtones=100 100 100\r\nhighlights=100 100 100\r\n";

} // namespace core
