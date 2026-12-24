#include "game/lens_range.hpp"

#include "core/hooks.hpp"
#include "core/image.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"
#include "core/settings.hpp"
#include "core/trace.hpp"
#include "game/lens_math.hpp"
#include "game/photo_mode.hpp"
#include "game/sites.hpp"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <string>

namespace game {
namespace {

namespace site = sites::lens;

// The ranges in use. Photo mode copies them once as it opens, so a changed setting is only
// taken over while it is closed (lens_range_tick), into the next slot: a thread that still
// reads the old one is not disturbed.
struct Setup {
    lens::FocusCurve focus;
    float aperture_min = 0; // 0 = stock
    int max_m = 0, min_f = 0; // the settings it was made from
};
Setup g_setups[8];
std::atomic<uint32_t> g_setup{0};
const Setup& setup() noexcept { return g_setups[g_setup.load(std::memory_order_acquire) % 8]; }

void load_setup() noexcept
{
    const int max_m = core::setting(core::Setting::FocusMax);
    const int min_f = core::setting(core::Setting::ApertureMin);
    const uint32_t next = g_setup.load(std::memory_order_relaxed) + 1;
    Setup& s = g_setups[next % 8];
    s.focus = lens::focus_curve(static_cast<unsigned>(max_m));
    s.aperture_min = min_f ? static_cast<float>(std::clamp(min_f, 5, 100)) / 10.0f : 0.0f;
    s.max_m = max_m;
    s.min_f = min_f;
    g_setup.store(next, std::memory_order_release);
}

void log_setup() noexcept
{
    const Setup& s = setup();
    PSP_INFO("lens sliders: focus %.1f-%.0f m (%s), aperture from f/%.1f%s", s.focus.lo, s.focus.hi,
             s.focus.wide ? "wide" : "stock", s.aperture_min, s.aperture_min > 0 ? "" : " (stock)");
}

std::atomic<bool> g_range_on{false}; // the four range hooks are all in place
bool g_push_hooked = false;

using ApplyFn = void(uintptr_t director, const float* settings);
using InverseFn = void(uintptr_t director, float* settings);
using RangesFn = bool(float* out);
using TextFn = uintptr_t(void* out, uint64_t a2, uint32_t key, uintptr_t args);
using PushFn = void(uintptr_t call);
using EaseFn = void(uintptr_t call);

ApplyFn* g_apply_orig = nullptr;
InverseFn* g_inverse_orig = nullptr;
RangesFn* g_ranges_orig = nullptr;
TextFn* g_text_orig = nullptr;
PushFn* g_push_orig = nullptr;
EaseFn* g_ease_orig = nullptr;

// Shared by the camera and script threads. Never held across a call into the game.
std::mutex g_mutex;
lens::FocusLink g_link;
uint64_t g_opened_at = 0; // when photo mode last set its sliders up

float at(uintptr_t base, uint32_t offset) noexcept
{
    return *reinterpret_cast<const float*>(base + offset);
}

// The Aperture slider's stock numbers for this session, with our lower end.
bool aperture_curve(uintptr_t director, lens::ApertureCurve& c) noexcept
{
    const uintptr_t range = *reinterpret_cast<const uintptr_t*>(director + site::kDirRange);
    if (!range || setup().aperture_min <= 0 || !(at(range, site::kRangeApertureMin) > setup().aperture_min))
        return false; // stock already goes this low
    c.lo = setup().aperture_min;
    c.hi = std::max(at(range, site::kRangeApertureMax), at(director, site::kDirEntryAperture));
    c.off = at(range, site::kRangeApertureOff);
    c.knee = at(director, site::kDirApertureKnee);
    return c.knee > 0 && c.hi > c.lo;
}

// Super debug: photo mode's eight camera sliders and what they come to, when one changes.
void trace_lens(uintptr_t director, const float* settings) noexcept
{
    static float s_last[10] = {};
    float v[10];
    std::copy_n(settings, 8, v);
    v[8] = at(director, site::kDirAperture);
    v[9] = at(director, site::kDirFocus);
    if (std::equal(v, v + 10, s_last))
        return;
    std::copy_n(v, 10, s_last);
    core::trace_state("lens", "f/%.3f, focus %.3f m, sliders %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f",
                      v[8], v[9], v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
}

// --- Slider positions to lens values, every camera frame --------------------------------

void apply_detour(uintptr_t director, const float* settings)
{
    g_apply_orig(director, settings);
    if (!g_range_on.load(std::memory_order_relaxed))
        return;
    if (setup().focus.wide)
        *reinterpret_cast<float*>(director + site::kDirFocus) =
            setup().focus.metres(settings[site::kLaneFocus]);
    lens::ApertureCurve c;
    if (aperture_curve(director, c))
        *reinterpret_cast<float*>(director + site::kDirAperture) =
            c.f_number(settings[site::kLaneAperture]);
    if (core::trace_on())
        trace_lens(director, settings);
}

// --- Lens values to slider positions, once as photo mode opens --------------------------

void inverse_detour(uintptr_t director, float* settings)
{
    g_inverse_orig(director, settings);
    if (!g_range_on.load(std::memory_order_relaxed))
        return;
    const float focus = at(director, site::kDirFocus);
    if (setup().focus.wide)
        settings[site::kLaneFocus] = setup().focus.slider(focus);
    const float aperture = at(director, site::kDirAperture);
    lens::ApertureCurve c;
    if (aperture_curve(director, c))
        settings[site::kLaneAperture] = c.slider(aperture);
    {
        std::lock_guard lock(g_mutex);
        g_link.open(settings[site::kLaneFocus]);
        g_opened_at = GetTickCount64();
    }
    PSP_INFO("lens sliders: opened at %.2f m (slider %.4f), f/%.2f (slider %.4f)", focus,
             settings[site::kLaneFocus], aperture, settings[site::kLaneAperture]);
}

// --- The script's copy of the ranges, and the readout it makes from it ------------------

bool ranges_detour(float* out)
{
    const bool ok = g_ranges_orig(out);
    if (!ok || !g_range_on.load(std::memory_order_relaxed))
        return ok;
    PSP_INFO("lens sliders: stock ranges: aperture f/%.2f-%.2f, field of view %.1f-%.1f deg, roll "
             "%.1f-%.1f deg, focus %.2f-%.2f m, distance %.2f-%.2f m",
             out[0], out[1], out[2], out[3], out[4], out[5], out[site::kOutFocusMin],
             out[site::kOutFocusMax], out[8], out[9]);
    out[site::kOutFocusMin] = lens::kReadoutLo;
    out[site::kOutFocusMax] = lens::kReadoutHi;
    if (setup().aperture_min > 0 && out[0] > setup().aperture_min)
        out[0] = setup().aperture_min;
    return ok;
}

// The number about to be formatted, when it is the Focus Distance row's: a one-element
// array holding a boxed float.
void fix_readout(uintptr_t args) noexcept
{
    uint32_t count = 0, kind = 0;
    uintptr_t box = 0, type = 0;
    float shown = 0;
    if (!core::guarded_copy(&count, args + site::kArrayCount, sizeof count) || count != 1 ||
        !core::guarded_copy(&box, args + site::kArrayFirst, sizeof box) || !box ||
        !core::guarded_copy(&type, box, sizeof type) || !type ||
        !core::guarded_copy(&kind, type + site::kTypeKind, sizeof kind) || kind != site::kKindFloat ||
        !core::guarded_copy(&shown, box + site::kBoxValue, sizeof shown))
        return;
    const int step = lens::readout_step(shown);
    if (step < 0)
        return;
    float metres = 0;
    {
        std::lock_guard lock(g_mutex);
        metres = g_link.row_metres(step, setup().focus);
    }
    metres = lens::shown_metres(metres, setup().focus.wide);
    core::guarded_store(box + site::kBoxValue, &metres, sizeof metres);
}

uintptr_t text_detour(void* out, uint64_t a2, uint32_t key, uintptr_t args)
{
    if (key == site::kMetresText && args && g_range_on.load(std::memory_order_relaxed))
        fix_readout(args);
    return g_text_orig(out, a2, key, args);
}

// --- The script sending its camera settings ---------------------------------------------

// `call` is the script call: its arguments' address at +0; the first argument is the address
// of the script's own copy of the eight settings, so what is put there stays.
void push_detour(uintptr_t call)
{
    uintptr_t args = 0, settings = 0;
    float in = 0;
    if (core::guarded_copy(&args, call, sizeof args) && args &&
        core::guarded_copy(&settings, args, sizeof settings) && settings) {
        const uintptr_t lane = settings + site::kLaneFocus * sizeof(float);
        if (core::guarded_copy(&in, lane, sizeof in)) {
            float out = in;
            uint32_t healed = 0, moved = 0;
            {
                std::lock_guard lock(g_mutex);
                healed = g_link.healed();
                moved = g_link.moved();
                out = g_link.on_push(in);
                healed = g_link.healed() - healed;
                moved = g_link.moved() - moved;
            }
            if (out != in)
                core::guarded_store(lane, &out, sizeof out);
            if (healed)
                PSP_INFO("autofocus: a camera setting was sending the old focus (slider %.4f); "
                         "kept %.4f",
                         in, out);
            if (moved)
                PSP_INFO("lens sliders: Focus Distance row brought to the focus, step %.0f",
                         in * lens::kFocusSteps);
        }
    }
    g_push_orig(call);
}

// How many steps a held left/right moves a row this time: (curve, how far into the press,
// from, to), and only the Focus Distance row has a range that makes `to` 100.
void ease_detour(uintptr_t call)
{
    uintptr_t args = 0, result = 0;
    uint32_t curve = 0;
    float held = 0, from = 0, to = 0, steps = 0;
    const bool ours = core::guarded_copy(&args, call, sizeof args) && args &&
                      core::guarded_copy(&result, call + 8, sizeof result) && result &&
                      core::guarded_copy(&curve, args, sizeof curve) &&
                      core::guarded_copy(&held, args + 0x8, sizeof held) &&
                      core::guarded_copy(&from, args + 0x10, sizeof from) &&
                      core::guarded_copy(&to, args + 0x18, sizeof to) &&
                      curve == site::kEaseRowCurve && from == 1.0f && std::fabs(to - 100.0f) < 0.01f;
    g_ease_orig(call);
    if (!ours || !core::guarded_copy(&steps, result, sizeof steps))
        return;
    float out = steps;
    {
        std::lock_guard lock(g_mutex);
        out = g_link.on_tick(held, steps);
    }
    if (out != steps)
        core::guarded_store(result, &out, sizeof out);
}

} // namespace

void lens_range_install() noexcept
{
    load_setup();

    // All four or none: a wide slider with a stock readout (or the reverse) would lie.
    const bool range =
        core::image_matches(site::kApplyRva, site::kApplyBytes) &&
        core::image_matches(site::kInverseRva, site::kInverseBytes) &&
        core::image_matches(site::kRangesRva, site::kRangesBytes) &&
        core::image_matches(site::kTextRva, site::kTextBytes) &&
        core::hook("lens text", site::kTextRva, &text_detour, &g_text_orig, site::kTextBytes) &&
        core::hook("lens ranges", site::kRangesRva, &ranges_detour, &g_ranges_orig,
                   site::kRangesBytes) &&
        core::hook("lens inverse", site::kInverseRva, &inverse_detour, &g_inverse_orig,
                   site::kInverseBytes) &&
        core::hook("lens apply", site::kApplyRva, &apply_detour, &g_apply_orig, site::kApplyBytes);
    if (!range) {
        g_setups[g_setup.load(std::memory_order_relaxed) % 8] = {};
        PSP_WARN("lens sliders: this build's lens code differs; stock ranges");
    }
    g_range_on.store(range, std::memory_order_release);

    g_push_hooked = core::hook("camera settings send", site::kPushRva, &push_detour, &g_push_orig,
                               site::kPushBytes);
    if (!g_push_hooked)
        PSP_WARN("autofocus: camera settings send differs; another setting may undo the focus");
    else if (!core::hook("menu row repeat", site::kEaseRva, &ease_detour, &g_ease_orig,
                         site::kEaseBytes))
        PSP_WARN("autofocus: menu repeat differs; the Focus Distance row will not catch up");
    if (range)
        log_setup();
}

void lens_range_tick() noexcept
{
    if (!g_range_on.load(std::memory_order_relaxed) || photo_camera_live())
        return;
    if (setup().max_m == core::setting(core::Setting::FocusMax) &&
        setup().min_f == core::setting(core::Setting::ApertureMin))
        return;
    load_setup();
    log_setup();
}

void lens_range_session_start() noexcept
{
    std::lock_guard lock(g_mutex);
    // The sliders may have been set up before the camera's first frame; what is older than
    // that is from the last session.
    if (GetTickCount64() - g_opened_at > 3000)
        g_link = {};
}

float lens_focus_max() noexcept { return setup().focus.hi; }
float lens_focus_min() noexcept { return setup().focus.lo; }
float lens_focus_slider(float metres) noexcept { return setup().focus.slider(metres); }

bool lens_focus_handover(float slider, float before) noexcept
{
    if (!g_push_hooked)
        return false;
    std::lock_guard lock(g_mutex);
    g_link.arm(slider, before);
    return true;
}

} // namespace game
