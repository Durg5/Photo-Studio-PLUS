#pragma once

// The lens sliders' arithmetic and the autofocus hand-over, free of any game access so
// tests/lens_test.cpp can check them offline.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>

namespace game::lens {

inline constexpr int kFocusSteps = 1000;     // the Focus Distance row's steps
inline constexpr int kFocusStepsPerPress = 10; // the most one press moves the row before it repeats
inline constexpr float kStockFocusMin = 0.2f;  // metres
inline constexpr float kStockFocusMax = 20.0f;

// 0..1; anything that is not a number counts as 0.
inline float unit(float t) noexcept
{
    return t > 0.0f ? std::min(t, 1.0f) : 0.0f;
}

// Slider position (0..1) <-> focus distance. The stock slider is a straight line over
// 0.2-20 m. The wide one is logarithmic: every step changes the distance by the same
// percentage, so it reaches far subjects without getting coarse up close.
struct FocusCurve {
    float lo = kStockFocusMin;
    float hi = kStockFocusMax;
    bool wide = false;

    float metres(float slider) const noexcept
    {
        const float t = unit(slider);
        if (!wide)
            return lo + (hi - lo) * t;
        if (t >= 1.0f)
            return hi;
        return static_cast<float>(lo * std::pow(static_cast<double>(hi) / lo, static_cast<double>(t)));
    }

    float slider(float metres) const noexcept
    {
        if (!(metres > lo))
            return 0.0f;
        if (metres >= hi)
            return 1.0f;
        if (!wide)
            return unit((metres - lo) / (hi - lo));
        return unit(static_cast<float>(std::log(static_cast<double>(metres) / lo) /
                                       std::log(static_cast<double>(hi) / lo)));
    }
};

// The curve for the ini's farthest distance; 0 (or anything not past stock) keeps stock.
inline FocusCurve focus_curve(unsigned max_metres) noexcept
{
    FocusCurve c;
    if (static_cast<float>(max_metres) > kStockFocusMax) {
        c.hi = static_cast<float>(std::min(max_metres, 5000u));
        c.wide = true;
    }
    return c;
}

// Metres as the row shows them. Stock always rounds to a centimetre; the wide range drops
// decimals where a step is far coarser than that.
inline float shown_metres(float metres, bool wide) noexcept
{
    const float scale = !wide || metres < 10.0f ? 100.0f : metres < 100.0f ? 10.0f : 1.0f;
    return std::round(metres * scale) / scale;
}

// The script builds the row's readout as round2(lo + (hi - lo) * step / 1000) from a private
// copy of the range. Given this range instead, the number it comes up with names the step,
// and no real distance looks like it.
inline constexpr float kReadoutLo = 100000.0f;
inline constexpr float kReadoutHi = kReadoutLo + static_cast<float>(kFocusSteps);

// The step in such a number, or -1 when it is some other number.
inline int readout_step(float shown) noexcept
{
    if (!(shown > kReadoutLo - 0.25f && shown < kReadoutHi + 0.25f))
        return -1;
    return static_cast<int>(std::lround(shown - kReadoutLo));
}

// The Aperture slider: f-number straight in slider^2 up to `knee`, a fixed "off" value past
// it. Same shape as stock; only `lo` is ours.
struct ApertureCurve {
    float lo = 1.0f;
    float hi = 11.0f;
    float off = 100.0f;
    float knee = 1.0f;

    float f_number(float slider) const noexcept
    {
        const float t2 = slider * slider;
        return t2 > knee ? off : lo + (hi - lo) * unit(t2 / knee);
    }

    float slider(float f) const noexcept
    {
        if (f > hi || !(hi > lo))
            return 1.0f;
        return std::sqrt(unit((f - lo) / (hi - lo)) * knee);
    }
};

inline bool same_lane(float a, float b) noexcept
{
    return std::fabs(a - b) < 1e-5f;
}

// Keeps the photo-mode script, its Focus Distance row and the real focus together.
//
// The script keeps its own copy of the camera settings and sends all of them whenever one
// changes, so a focus set behind its back is lost at the next Aperture (or any other)
// change. Every such send goes through on_push(), which tells a send caused by the Focus
// Distance row from the others and gives the others the real focus.
//
// The row's step is a third copy, which only a held left/right changes. It is off after an
// autofocus, and each time its tab is built: the script then puts it at a tenth of the
// right step (it scales by 100 what its own setter divides by 1000). While it is off, a
// press moves the real focus by as many steps as it moved the row, and the next tick of the
// same press brings the row to where the focus is (on_tick()).
class FocusLink {
public:
    // Photo mode opened with focus at `slider` (0..1).
    void open(float slider) noexcept
    {
        *this = FocusLink{};
        want_ = script_ = unit(slider);
    }

    // Autofocus set `want` over `before`.
    void arm(float want, float before) noexcept
    {
        if (script_ < 0.0f)
            script_ = before;
        want_ = unit(want);
        aligned_ = false;
        dir_ = 0;
        tick_ = Tick::None;
    }

    // The script asks how many steps a held press moves the row this time: `held` is how
    // far into the press it is (0 at its start), `steps` its own answer, always positive;
    // it multiplies the result by the press's direction.
    float on_tick(float held, float steps) noexcept
    {
        if (want_ < 0.0f)
            return steps;
        const Tick last = tick_;
        // The first tick feels for the row even when it was in step: its tab may be new.
        tick_ = aligned_ && held > 0.0f ? Tick::Moving : Tick::Feeling;
        limit_ = std::max(1, static_cast<int>(std::lround(steps)));
        if (held <= 0.0f)
            dir_ = 0;
        if (aligned_ || held <= 0.0f)
            return steps;
        // The last tick moved nothing: the press pushes against the end the row is at.
        if (last == Tick::Feeling && dir_ == 0 && (row_ == 0 || row_ == kFocusSteps))
            dir_ = row_ == 0 ? -1 : 1;
        if (dir_ == 0 || row_ < 0)
            return steps;
        target_ = step_of(want_);
        if (target_ == row_) {
            aligned_ = true;
            tick_ = Tick::Moving;
            return steps;
        }
        tick_ = Tick::Aligning;
        return static_cast<float>(dir_ * (target_ - row_));
    }

    // The script is sending its settings with focus at `in`: the focus to send instead.
    float on_push(float in) noexcept
    {
        const Tick tick = tick_;
        const int limit = tick == Tick::None ? kFocusStepsPerPress : limit_;
        tick_ = Tick::None;
        if (want_ < 0.0f) // nothing to keep: autofocus unused and the opening not seen
            return script_ = in;
        const int step = step_of(in);
        if (tick == Tick::Aligning && step == target_ && on_grid(in)) {
            row_ = step;
            aligned_ = true;
            ++moved_;
            return script_ = want_ = in;
        }
        if (same_lane(in, want_) || same_lane(in, script_)) { // another setting's send
            if (!same_lane(in, want_))
                ++healed_;
            return script_ = want_;
        }
        const int by = moved_by(step, limit);
        if (on_grid(in) && by != 0 && !(aligned_ && tick == Tick::Moving)) {
            // The row, while it stands for another step than its own.
            aligned_ = aligned_ && row_ >= 0 && step == row_ + by;
            dir_ = by > 0 ? 1 : -1;
            row_ = step;
            want_ = aligned_ ? in : unit(want_ + static_cast<float>(by) / kFocusSteps);
            return script_ = want_;
        }
        if (on_grid(in) && (tick == Tick::Feeling || !aligned_)) {
            // The row, from a step not known here: learn it, and leave the focus alone.
            row_ = step;
            dir_ = 0;
            aligned_ = false;
            return script_ = want_;
        }
        // The row in step with the focus, or a new focus from the game itself.
        aligned_ = on_grid(in);
        if (aligned_)
            row_ = step;
        return script_ = want_ = in;
    }

    // Metres the row should show at `step`. The text may be made before or after the send.
    float row_metres(int step, const FocusCurve& curve) const noexcept
    {
        const float own = static_cast<float>(step) / kFocusSteps;
        // A tick at the end of the range is never sent, so one may still be pending here.
        const bool ran = tick_ == Tick::Moving && std::abs(step - row_) <= limit_;
        if (want_ < 0.0f || (aligned_ && (ran || step == row_)) ||
            (tick_ == Tick::Aligning && step == target_))
            return curve.metres(own);
        if (tick_ == Tick::None || tick_ == Tick::Moving)
            return curve.metres(step == row_ || step == built_step() ? want_ : own);
        const int by = moved_by(step, limit_);
        return curve.metres(by ? unit(want_ + static_cast<float>(by) / kFocusSteps) : want_);
    }

    bool aligned() const noexcept { return aligned_; }
    uint32_t healed() const noexcept { return healed_; }
    uint32_t moved() const noexcept { return moved_; }

private:
    // What the script last asked on_tick(), until its send.
    enum class Tick : uint8_t { None, Feeling, Aligning, Moving };

    static int step_of(float lane) noexcept
    {
        return static_cast<int>(std::lround(unit(lane) * kFocusSteps));
    }
    static bool on_grid(float lane) noexcept
    {
        return same_lane(lane, static_cast<float>(step_of(lane)) / kFocusSteps);
    }
    // Where the script puts the row as it builds the tab.
    int built_step() const noexcept { return static_cast<int>(std::lround(want_ * 100.0f)); }

    // Steps a press moved the row to get to `step`: from where it was last seen, or from
    // where the script puts it. 0 = from neither.
    int moved_by(int step, int limit) const noexcept
    {
        for (const int from : {row_, built_step()})
            if (from >= 0 && step != from && std::abs(step - from) <= limit)
                return step - from;
        return 0;
    }

    float want_ = -1;   // the real focus, 0..1; negative = not known
    float script_ = -1; // the script's copy
    int row_ = -1;      // the row's step when last seen; negative = not known
    int target_ = 0;
    int limit_ = 1; // the most steps the last tick can have moved the row
    int dir_ = 0; // the press's direction, 0 = not known
    Tick tick_ = Tick::None;
    bool aligned_ = false; // the row's step is the real focus
    uint32_t healed_ = 0, moved_ = 0;
};

} // namespace game::lens
