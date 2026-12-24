#include "game/look.hpp"

#include "capture/grab.hpp"
#include "core/hooks.hpp"
#include "core/image.hpp"
#include "core/log.hpp"
#include "core/looks.hpp"
#include "core/memory.hpp"
#include "core/settings.hpp"
#include "core/trace.hpp"
#include "game/photo_mode.hpp"
#include "game/timeflow.hpp"

#include <cstdint>
#include <cstdio>
#include <iterator>
#include <string>

namespace game {
namespace {

// Last step of the frame's colour and light update: lays the screen effects over the frame's
// values, photo mode's own sliders among them. Called once per update, from its end; the
// renderer reads the values afterwards.
constexpr uint32_t kLastStepRva = 0x0049'4CA0;
inline constexpr uint8_t kLastStepBytes[] = {0x56, 0x48, 0x83, 0xEC, 0x20, 0x31,
                                             0xC9, 0x31, 0xF6, 0xE8};
// The frame's grading values (f32 x88), laid out as core::look_apply expects. Photo mode's
// sliders use a second set of the same shape, which stays untouched.
constexpr uint32_t kGradeRva = 0x0AB4'9B40;

using LastStepFn = void();
LastStepFn* g_orig = nullptr;

// Only on the thread that runs the update.
void last_step_detour()
{
    g_orig();
    static int s_said = 0;
    static core::Look s_own;
    static int s_own_index = -1;
    const int n = core::setting(core::Setting::Look);
    // A long exposure can stall the photo camera for a moment; the look must not blink then.
    const bool open = photo_camera_live() || timeflow_released() || capture::grab_shooting();
    if (n <= 0 || n >= core::kLookCount || !open) {
        if (n <= 0)
            s_said = 0;
        return;
    }
    const core::Look* look = nullptr;
    if (n < core::kBuiltInLooks) {
        look = &core::kLooks[n];
    } else {
        const int own = n - core::kBuiltInLooks;
        if (core::own_look(own, s_own))
            s_own_index = own;
        if (s_own_index != own)
            return;
        look = &s_own;
    }
    float v[core::kGradeCount];
    const uintptr_t at = core::image().at(kGradeRva);
    if (!core::guarded_copy(v, at, sizeof v))
        return;
    const bool had = v[0] > 0.0f;
    core::look_apply(v, *look, static_cast<float>(core::setting(core::Setting::LookStrength)) / 100.0f);
    const bool ok = core::guarded_store(at, v, sizeof v);
    if (s_said != n) {
        s_said = n;
        PSP_INFO("look: %s %s (the scene had %s grade of its own)", core::look_name(n).c_str(),
                 ok ? "on" : "could not be set", had ? "a" : "no");
    }
}

void trace_grade(const char* name, uintptr_t at) noexcept
{
    float v[core::kGradeCount];
    if (!core::guarded_copy(v, at, sizeof v))
        return;
    std::string line;
    char t[24];
    for (const float x : v) {
        std::snprintf(t, sizeof t, " %.4g", x);
        line += t;
    }
    core::trace("grade of %s:%s", name, line.c_str());
}

} // namespace

void look_trace() noexcept
{
    if (!core::trace_on())
        return;
    try {
        const uintptr_t at = core::image().at(kGradeRva);
        trace_grade("the scene, look included", at);
        trace_grade("photo mode's sliders", at + core::kGradeCount * sizeof(float));
    } catch (...) {
    }
}

bool look_install() noexcept
{
    static_assert(core::kGradeCount == core::kGradeFirst + 4 * core::kGradeBlock);
    return core::hook("photo look", kLastStepRva, &last_step_detour, &g_orig, kLastStepBytes);
}

} // namespace game
