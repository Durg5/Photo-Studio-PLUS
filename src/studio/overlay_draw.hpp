#pragma once

// What the settings overlay looks like. Only needs the host's drawing table, so
// tests/overlay_test.cpp can run it offline. Newer hosts give sharp text in three weights and
// gradients; on older ones the same layout is drawn with plain text and flat colours.

#include "core/settings_table.hpp"
#include "studio/draw_api.hpp"

#include <algorithm>
#include <string>
#include <string_view>

namespace studio {

struct OverlayView {
    int row = 0;
    int values[core::kSettingCount] = {};
    int at_start[core::kSettingCount] = {}; // what the game started with
    int opened[core::kSettingCount] = {};   // what this photo mode session opened with
    core::Look own[core::kOwnLooks] = {};   // the player's own looks, for the swatches
    bool keyboard = false;                  // opened with the key: name keys, not buttons
};

class OverlayPainter {
public:
    explicit OverlayPainter(const vise_draw_api_v1& d) noexcept
        : d_(static_cast<const DrawApi&>(d)), u_(d.viewport_height / 1080.0f),
          sharp_(d.size >= kDrawTextPx && d_.draw_text_px && d_.measure_text_px),
          gradients_(d.size >= kDrawGradient && d_.draw_rect_gradient)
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
        constexpr float kW = 620, kPad = 30, kRow = 44, kTop = 118, kHelp = 172, kFoot = 50;
        const float x = d_.viewport_width / u_ - kW - 60;
        const float h = kTop + kRow * static_cast<float>(count) + kHelp + kFoot;
        constexpr float y = 130;
        const float left = x + kPad, right = x + kW - kPad;

        if (gradients_)
            gradient(x, y, kW, h, kPanelTop, kPanelEnd, kDown);
        else
            rect(x, y, kW, h, kPanel);
        rect(x, y, kW, 3, kAccent);
        text(left, y + 22, 16, kDim, VISE_TEXT_ALIGN_LEFT, "PHOTO STUDIO PLUS", kSemibold);
        tabs(left, y + 54, right - left, static_cast<size_t>(sel.page));

        for (int i = 0; i < count; ++i)
            row(x, y + kTop + kRow * static_cast<float>(i), kW, kRow, left, right,
                core::kSettings[static_cast<size_t>(first + i)], v);

        const float below = y + kTop + kRow * static_cast<float>(count) + 12;
        rule(left, below, right - left);
        float ty = paragraph(left, below + 14, right - left, 19, kGrey, sel.help);
        const bool wait = waiting(sel, v);
        ty = paragraph(left, ty + 5, right - left, 17, wait ? kAmber : kDim,
                       std::string(core::applies_words(sel.applies)) + ".  Default: " +
                           core::setting_words(sel, sel.def));
        if (sel.id == core::Setting::Look || sel.id == core::Setting::LookStrength)
            swatches(left, ty + 8, right - left, v);

        rect(x, y + h - kFoot, kW, kFoot, kFootBack);
        const char* foot = v.keyboard ? "Arrows: change   Tab / Q: page   Space: default   Backspace: close"
                                      : "D-pad: change   LB / RB: page   X: default   B: close";
        const float foot_w = width(foot, 17, kRegular);
        text(left, y + h - kFoot + 16, 17 * std::min(1.0f, (right - left) / std::max(foot_w, 1.0f)),
             kDim, VISE_TEXT_ALIGN_LEFT, foot);
    }

private:
    struct Color {
        float r, g, b, a;
    };
    static constexpr Color kPanel{0.02f, 0.03f, 0.04f, 0.82f}, kPanelTop{0.05f, 0.07f, 0.10f, 0.90f},
        kPanelEnd{0.01f, 0.01f, 0.02f, 0.80f}, kFootBack{0, 0, 0, 0.30f}, kWhite{1, 1, 1, 0.97f},
        kGrey{1, 1, 1, 0.80f}, kDim{1, 1, 1, 0.56f}, kFaint{1, 1, 1, 0.20f}, kClear{1, 1, 1, 0.0f},
        kAmber{1.0f, 0.76f, 0.30f, 1}, kAccent{0.36f, 0.80f, 0.96f, 1},
        kChosen{0.36f, 0.80f, 0.96f, 0.30f}, kChosenEnd{0.36f, 0.80f, 0.96f, 0.05f},
        kChosenFlat{0.36f, 0.80f, 0.96f, 0.20f}, kKnob{0.04f, 0.06f, 0.08f, 1};

    // Changed, but the game still runs with the old value.
    static bool waiting(const core::SettingSpec& s, const OverlayView& v) noexcept
    {
        const auto i = static_cast<size_t>(s.id);
        return (s.applies == core::Applies::Restart && v.values[i] != v.at_start[i]) ||
               (s.applies == core::Applies::NextOpen && v.values[i] != v.opened[i]);
    }

    // The page names in one line, the open one lit and underlined; shrunk together if the
    // host's letters are wide.
    void tabs(float x, float y, float max, size_t open) const
    {
        constexpr float kGap = 24, kSize = 20;
        float w[core::kPageCount] = {}, total = kGap * static_cast<float>(core::kPageCount - 1);
        for (size_t p = 0; p < core::kPageCount; ++p)
            total += w[p] = width(core::kPageNames[p], kSize, kSemibold);
        const float fit = std::min(1.0f, max / std::max(total, 1.0f));
        rect(x, y + 38, max, 1.5f, kFaint);
        for (size_t p = 0; p < core::kPageCount; ++p) {
            const bool on = p == open;
            text(x, y + 6, kSize * fit, on ? kWhite : kDim, VISE_TEXT_ALIGN_LEFT, core::kPageNames[p],
                 kSemibold);
            if (on)
                rect(x, y + 36, w[p] * fit, 3.5f, kAccent);
            x += (w[p] + kGap) * fit;
        }
    }

    void row(float x, float y, float w, float h, float left, float right, const core::SettingSpec& s,
             const OverlayView& v) const
    {
        const auto n = static_cast<size_t>(s.id);
        const int value = v.values[n];
        const bool on = static_cast<int>(n) == v.row;
        if (on) {
            if (gradients_)
                gradient(x, y, w, h, kChosen, kChosenEnd, kAcross);
            else
                rect(x, y, w, h, kChosenFlat);
            rect(x, y, 4, h, kAccent);
        }
        const Weight weight = on ? kSemibold : kRegular;
        const Color& ink = waiting(s, v) ? kAmber : on ? kWhite : kGrey;
        text(left, y + 11, 21, on ? kWhite : kGrey, VISE_TEXT_ALIGN_LEFT, s.label, weight);

        const std::string words = core::setting_words(s, value);
        const float edge = right - 18; // room for the arrow
        float value_w = 0;
        if (s.shown == core::Shown::OnOff) {
            constexpr float kSwitchW = 42, kSwitchH = 22;
            const float sx = edge - kSwitchW, sy = y + (h - kSwitchH) / 2;
            rect(sx, sy, kSwitchW, kSwitchH, value ? kAccent : kFaint, kSwitchH / 2);
            rect(value ? sx + kSwitchW - 19 : sx + 3, sy + 3, 16, 16, value ? kKnob : kGrey, 8);
            text(sx - 12, y + 11, 21, ink, VISE_TEXT_ALIGN_RIGHT, words, weight);
            value_w = kSwitchW + 12 + width(words, 21, weight);
        } else {
            text(edge, y + 11, 21, ink, VISE_TEXT_ALIGN_RIGHT, words, weight);
            value_w = width(words, 21, weight);
        }
        if (!on)
            return;
        text(right, y + 11, 21, kAccent, VISE_TEXT_ALIGN_RIGHT, ">", kBold);
        text(edge - value_w - 10, y + 11, 21, kAccent, VISE_TEXT_ALIGN_RIGHT, "<", kBold);
        // Where the value sits between its lowest and highest step.
        if (s.steps.size() > 2 && s.shown != core::Shown::Key) {
            size_t at = 0;
            while (at + 1 < s.steps.size() && s.steps[at + 1] <= value)
                ++at;
            const float part = static_cast<float>(at) / static_cast<float>(s.steps.size() - 1);
            rect(left, y + h - 5, right - left, 2, kFaint);
            if (part > 0)
                rect(left, y + h - 5, (right - left) * part, 2, kAccent);
        }
    }

    // What the look does to a few everyday colours: the scene's own above, the look's below.
    void swatches(float x, float y, float w, const OverlayView& v) const
    {
        constexpr core::Rgb kScene[] = {{0.06f, 0.07f, 0.09f}, {0.16f, 0.32f, 0.62f}, {0.44f, 0.68f, 0.90f},
                                        {0.20f, 0.42f, 0.20f}, {0.86f, 0.64f, 0.50f}, {0.95f, 0.45f, 0.20f},
                                        {0.92f, 0.22f, 0.62f}, {0.96f, 0.94f, 0.90f}};
        const int n = v.values[static_cast<size_t>(core::Setting::Look)];
        const core::Look look = n >= core::kBuiltInLooks && n < core::kLookCount
                                    ? v.own[n - core::kBuiltInLooks]
                                    : core::kLooks[std::clamp(n, 0, core::kBuiltInLooks - 1)];
        const float strength =
            static_cast<float>(v.values[static_cast<size_t>(core::Setting::LookStrength)]) / 100.0f;
        const float one = w / static_cast<float>(std::size(kScene));
        for (size_t i = 0; i < std::size(kScene); ++i) {
            const core::Rgb& a = kScene[i];
            const core::Rgb b = core::look_preview(a, look, strength);
            const float at = x + one * static_cast<float>(i);
            rect(at, y, one - 4, 8, {a.r, a.g, a.b, 1});
            const Color lit{b.r, b.g, b.b, 1}, shade{b.r * 0.7f, b.g * 0.7f, b.b * 0.7f, 1};
            if (gradients_)
                gradient(at, y + 10, one - 4, 20, lit, shade, kDown);
            else
                rect(at, y + 10, one - 4, 20, lit);
        }
    }

    void rect(float x, float y, float w, float h, const Color& c, float round = 0) const
    {
        d_.draw_rect(d_.ctx, x * u_, y * u_, w * u_, h * u_, c.r, c.g, c.b, c.a, round * u_);
    }
    void gradient(float x, float y, float w, float h, const Color& a, const Color& b, Direction to) const
    {
        d_.draw_rect_gradient(d_.ctx, x * u_, y * u_, w * u_, h * u_, a.r, a.g, a.b, a.a, b.r, b.g, b.b,
                              b.a, to);
    }
    void rule(float x, float y, float w) const
    {
        if (gradients_)
            gradient(x, y, w, 1.5f, kFaint, kClear, kAcross);
        else
            rect(x, y, w, 1.5f, kFaint);
    }

    // Text `size` units high; one unit is a 1080th of the screen height.
    float scale(float size) const noexcept { return size * u_ / line_; }
    void text(float x, float y, float size, const Color& c, int32_t align, std::string_view s,
              Weight weight = kRegular) const
    {
        if (sharp_)
            d_.draw_text_px(d_.ctx, x * u_, y * u_, {s.data(), s.size()}, size * u_, weight, c.r, c.g,
                            c.b, c.a, align);
        else
            d_.draw_text(d_.ctx, x * u_, y * u_, {s.data(), s.size()}, scale(size), c.r, c.g, c.b, c.a,
                         align);
    }
    float width(std::string_view s, float size, Weight weight) const
    {
        float w = 0, h = 0;
        if (sharp_)
            d_.measure_text_px(d_.ctx, {s.data(), s.size()}, size * u_, weight, &w, &h);
        else
            d_.measure_text(d_.ctx, {s.data(), s.size()}, scale(size), &w, &h);
        return w / u_;
    }
    // Breaks between words; returns the y below the last line.
    float paragraph(float x, float y, float max, float size, const Color& c, std::string_view s) const
    {
        while (!s.empty()) {
            size_t take = s.size();
            while (width(s.substr(0, take), size, kRegular) > max) {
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

    const DrawApi& d_;
    float u_, line_ = 13.0f;
    bool sharp_, gradients_;
};

} // namespace studio
