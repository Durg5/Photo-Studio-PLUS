#pragma once

// What the settings overlay looks like. Only needs the host's drawing table, so
// tests/overlay_test.cpp can run it offline.

#include "core/settings_table.hpp"

#include <vise.h>

#include <algorithm>
#include <string>
#include <string_view>

namespace studio {

struct OverlayView {
    int row = 0;
    int values[core::kSettingCount] = {};
    int at_start[core::kSettingCount] = {}; // what the game started with
    int opened[core::kSettingCount] = {};   // what this photo mode session opened with
    bool keyboard = false;                  // opened with the key: name keys, not buttons
};

class OverlayPainter {
public:
    explicit OverlayPainter(const vise_draw_api_v1& d) noexcept : d_(d), u_(d.viewport_height / 1080.0f)
    {
        float w = 0, h = 0;
        d_.measure_text(d_.ctx, {"Ag", 2}, 1.0f, &w, &h);
        line_ = h > 1.0f ? h : 13.0f;
    }

    void draw(const OverlayView& v)
    {
        const core::SettingSpec& sel = core::kSettings[static_cast<size_t>(v.row)];
        int first = 0, count = 0;
        for (size_t i = 0; i < core::kSettingCount; ++i)
            if (core::kSettings[i].page == sel.page) {
                if (!count)
                    first = static_cast<int>(i);
                ++count;
            }
        constexpr float kW = 600, kPad = 28, kRow = 44, kTop = 122, kHelp = 150, kFoot = 48;
        const float x = d_.viewport_width / u_ - kW - 60;
        const float h = kTop + kRow * static_cast<float>(count) + kHelp + kFoot;
        constexpr float y = 160; // below the corner label
        const float left = x + kPad, right = x + kW - kPad;

        rect(x, y, kW, h, kPanel);
        text(left, y + 20, 17, kDim, VISE_TEXT_ALIGN_LEFT, "PHOTO STUDIO PLUS");
        text(left, y + 46, 30, kWhite, VISE_TEXT_ALIGN_LEFT, core::kPageNames[static_cast<size_t>(sel.page)]);
        // One mark per page, the current one lit.
        for (size_t p = 0; p < core::kPageCount; ++p)
            rect(right - static_cast<float>(core::kPageCount - p) * 34 + 6, y + 64, 28, 4,
                 p == static_cast<size_t>(sel.page) ? kWhite : kFaint);
        line(left, y + 96, right, kFaint);

        for (int i = 0; i < count; ++i) {
            const auto n = static_cast<size_t>(first + i);
            const core::SettingSpec& s = core::kSettings[n];
            const float ry = y + kTop - 14 + kRow * static_cast<float>(i);
            const bool on = static_cast<int>(n) == v.row;
            if (on)
                rect(x + 12, ry, kW - 24, kRow, kWhite);
            const Color& ink = on ? kBlack : kWhite;
            text(left, ry + 11, 22, ink, VISE_TEXT_ALIGN_LEFT, s.label);
            const std::string words = core::setting_words(s, v.values[n]);
            if (on) {
                const float w = width(words, 22);
                text(right, ry + 11, 22, ink, VISE_TEXT_ALIGN_RIGHT, ">");
                text(right - 24, ry + 11, 22, ink, VISE_TEXT_ALIGN_RIGHT, words);
                text(right - 24 - w - 12, ry + 11, 22, ink, VISE_TEXT_ALIGN_RIGHT, "<");
            } else {
                text(right - 24, ry + 11, 22, waiting(s, v) ? kAmber : kGrey, VISE_TEXT_ALIGN_RIGHT,
                     words);
            }
        }

        float ty = y + kTop + kRow * static_cast<float>(count);
        line(left, ty, right, kFaint);
        ty = paragraph(left, ty + 14, right - left, 19, kGrey, sel.help);
        const bool wait = waiting(sel, v);
        ty = paragraph(left, ty + 6, right - left, 19, wait ? kAmber : kDim,
                       std::string(core::applies_words(sel.applies)) + ".  Default: " +
                           core::setting_words(sel, sel.def));
        const char* foot = v.keyboard ? "Arrows: change   Tab / Q: page   Space: default   Backspace: close"
                                      : "D-pad: change   LB / RB: page   X: default   B: close";
        const float foot_w = width(foot, 17);
        text(left, y + h - 38, 17 * std::min(1.0f, (right - left) / std::max(foot_w, 1.0f)), kDim,
             VISE_TEXT_ALIGN_LEFT, foot);
    }

private:
    struct Color {
        float r, g, b, a;
    };
    static constexpr Color kPanel{0.02f, 0.02f, 0.03f, 0.78f}, kWhite{1, 1, 1, 0.96f},
        kBlack{0.03f, 0.03f, 0.04f, 1}, kGrey{1, 1, 1, 0.78f}, kDim{1, 1, 1, 0.55f},
        kFaint{1, 1, 1, 0.22f}, kAmber{1.0f, 0.76f, 0.30f, 1};

    // Changed, but the game still runs with the old value.
    static bool waiting(const core::SettingSpec& s, const OverlayView& v) noexcept
    {
        const auto i = static_cast<size_t>(s.id);
        return (s.applies == core::Applies::Restart && v.values[i] != v.at_start[i]) ||
               (s.applies == core::Applies::NextOpen && v.values[i] != v.opened[i]);
    }

    void rect(float x, float y, float w, float h, const Color& c) const
    {
        d_.draw_rect(d_.ctx, x * u_, y * u_, w * u_, h * u_, c.r, c.g, c.b, c.a, 0.0f);
    }
    void line(float x, float y, float x2, const Color& c) const { rect(x, y, x2 - x, 1.5f, c); }

    // Text `size` units high; one unit is a 1080th of the screen height.
    float scale(float size) const noexcept { return size * u_ / line_; }
    void text(float x, float y, float size, const Color& c, int32_t align, std::string_view s) const
    {
        d_.draw_text(d_.ctx, x * u_, y * u_, {s.data(), s.size()}, scale(size), c.r, c.g, c.b, c.a, align);
    }
    float width(std::string_view s, float size) const
    {
        float w = 0, h = 0;
        d_.measure_text(d_.ctx, {s.data(), s.size()}, scale(size), &w, &h);
        return w / u_;
    }
    // Breaks between words; returns the y below the last line.
    float paragraph(float x, float y, float max, float size, const Color& c, std::string_view s) const
    {
        while (!s.empty()) {
            size_t take = s.size();
            while (width(s.substr(0, take), size) > max) {
                const size_t space = s.rfind(' ', take - 1);
                if (space == std::string_view::npos || space == 0)
                    break;
                take = space;
            }
            text(x, y, size, c, VISE_TEXT_ALIGN_LEFT, s.substr(0, take));
            s.remove_prefix(std::min(s.size(), take + 1));
            y += size * 1.3f;
        }
        return y;
    }

    const vise_draw_api_v1& d_;
    float u_, line_ = 13.0f;
};

} // namespace studio
