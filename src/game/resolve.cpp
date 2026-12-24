#include "game/resolve.hpp"

#include "core/image.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"

namespace game {
namespace {

Resolved g_resolved{};

bool check_code(const sites::Code& site, int& failures) noexcept
{
    const bool ok = core::image_matches(site.rva, site.expected);
    if (!ok) {
        ++failures;
        PSP_WARN("site '%s' does not match this build; its feature is off", site.name);
    }
    return ok;
}

uintptr_t resolve_anchor(const sites::Anchor& a, int& failures) noexcept
{
    const core::Image& img = core::image();
    if (core::image_matches(a.rva, a.opcode)) {
        if (const auto disp = core::read<int32_t>(img.at(a.rva) + a.disp_offset)) {
            const uintptr_t target = img.at(a.rva) + a.length + static_cast<intptr_t>(*disp);
            if (target == img.at(a.target))
                return target;
        }
    }
    ++failures;
    PSP_WARN("anchor '%s' does not resolve on this build; its feature is off", a.name);
    return 0;
}

} // namespace

int resolve_all(Resolved& out) noexcept
{
    int failures = 0;
    out.cam_update = check_code(sites::kCamUpdate, failures);
    out.cam_collision = check_code(sites::kCamCollision, failures);
    out.time_module = check_code(sites::kTimeModule, failures);
    out.screenshot = check_code(sites::kScreenshot, failures);
    out.screenshot_worker = check_code(sites::kScreenshotWorker, failures);
    out.thread_count = resolve_anchor(sites::kThreadCount, failures);
    out.thread_array = resolve_anchor(sites::kThreadArray, failures);
    out.held_latch = resolve_anchor(sites::kHeldLatch, failures);
    out.pause_mirror = resolve_anchor(sites::kPauseMirror, failures);
    out.pause_bits = resolve_anchor(sites::kPauseBits, failures);
    out.pause_flag = resolve_anchor(sites::kPauseFlag, failures);
    out.pause_latch_set = resolve_anchor(sites::kPauseLatchSet, failures);
    out.pause_latch_clear = resolve_anchor(sites::kPauseLatchClear, failures);
    out.time_scale = resolve_anchor(sites::kTimeScale, failures);
    out.time_scale_lock = resolve_anchor(sites::kTimeScaleLock, failures);
    out.main_clock = resolve_anchor(sites::kMainClock, failures);
    out.render_clock = resolve_anchor(sites::kRenderClock, failures);
    out.photo_state = resolve_anchor(sites::kPhotoState, failures);
    out.mission_state = resolve_anchor(sites::kMissionState, failures);
    out.feature_locks = resolve_anchor(sites::kFeatureLocks, failures);
    out.context_on_groups = resolve_anchor(sites::kContextOnGroups, failures);
    out.context_on = resolve_anchor(sites::kContextOn, failures);
    out.context_calls_groups = resolve_anchor(sites::kContextCallsGroups, failures);
    out.context_calls = resolve_anchor(sites::kContextCalls, failures);
    out.cutscene = resolve_anchor(sites::kCutscene, failures);
    out.photo_request = resolve_anchor(sites::kPhotoRequest, failures);
    g_resolved = out;
    PSP_INFO("sites: %d failed of 26", failures);
    return failures;
}

const Resolved& resolved() noexcept { return g_resolved; }

} // namespace game
