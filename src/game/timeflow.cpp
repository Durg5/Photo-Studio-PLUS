#include "game/timeflow.hpp"

#include "core/hooks.hpp"
#include "core/image.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"
#include "game/follow.hpp"
#include "game/photo_mode.hpp"
#include "game/resolve.hpp"
#include "game/sites.hpp"

#include <windows.h>
#include <intrin.h>
#include <mutex>
#include <tlhelp32.h>

#include <atomic>
#include <cstring>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdint>

namespace game {

namespace {

// Takes no arguments; the return register is passed through untouched in case a caller reads it.
using TimeModuleFn = uint64_t();
TimeModuleFn* g_orig = nullptr;
std::atomic<bool> g_release{false};
std::atomic<uint32_t> g_released_passes{0};
// Cleared when photo mode asks to close (its clear latch), so the hold is not put back.
bool g_hold_wanted = true;
// Time scale for released passes: each pass then advances the world by
// scale x the real frame time, so every rendered frame is one slice of the exposure.
std::atomic<float> g_scale{1.0f};
constexpr int kChannels = 7;
std::atomic<float> g_slice{0.0f};
// Slowest the world is run. Fast shutters need it tiny: 1/8000 s over 16 frames is about
// 8 microseconds of game time per frame, a scale of ~0.0005 at 60 fps.
constexpr double kMinScale = 0.00001;
std::atomic<DWORD> g_update_tid{0};
std::atomic<ULONGLONG> g_last_pass_ms{0};
std::atomic<uint64_t> g_game_ns{0};
// The engine's frame time for the next pass is predicted from the last one (the render
// clock is unscaled and advances every pass); what the pass really advanced is read back
// from the main game clock, and any difference is carried into the next pass.
double g_carry = 0.0;

// --- released-pass watchdog -----------------------------------------------
// Reports (once per exposure) a released pass that stops stepping, with the job-queue
// state, so a stalled exposure leaves evidence. It changes nothing in the game.
std::atomic<bool> g_watchdog_run{true};
HANDLE g_watchdog_thread = nullptr;
std::atomic<bool> g_wd_logged{false};
// After the shot: the 21:05 run finished the whole in-car exposure and then froze in normal
// play. For 10 s after a release ends, a busy counter of *(0x7C17A00) holding its waiter bit
// for 1.5 s is reported once with the stranded item, steps, lanes and every thread.
std::atomic<ULONGLONG> g_rel_end_ms{0};
std::atomic<bool> g_post_logged{true};
// Diagnostics for the in-car stall (kick/submit/body/wait hooks and the hardware write
// watch). Off in normal builds: they cost a detour on hot game functions.
constexpr bool kJobTrace = false;
// Stall diagnostics only (DR0/DR1 write watch on the main batch, step and pool dump at a
// stall). Read-only; armed only during a released pass.
constexpr bool kStallDiag = true;
// The DR0/DR1 write watch (one instant crash at 13:35 right after arming); off now that
// the outstanding steps are known.
constexpr bool kStallWatch = true; // retargeted: busy counters 3/4 of *(0x7C17A00)
void trace_summary(const char* when) noexcept;
void pose_service() noexcept;
// ScriptCommand_TASK_SET_ANIM_RATE 0x04C03F00: set an anim-rate slot on a ped. Declared
// here because the service runs from the time-module detour (the game update thread).
using SetAnimRateFn = void(uint32_t id, uint32_t slot, uint32_t unused_r8, uint32_t flags_r9,
                           float x0, float x1, float rate);
SetAnimRateFn* g_set_anim_rate = nullptr;
// Pose request for pose_service(): -1 idle, 0 freeze requested, 1 restore requested.
std::atomic<int> g_pose_req{-1};
std::atomic<uint32_t> g_pose_retries{0};
std::atomic<uint32_t> g_pose_calls{0};
// Nonzero while a freeze is active on that entity id (for the unload safety restore).
std::atomic<uint32_t> g_pose_frozen_id{0};
std::atomic<int> g_pose_on{1};
void watch_print(const char* when) noexcept;
void watch_unmatched(const char* when) noexcept;
void dump_main_steps(const char* when) noexcept;
void camstep_print(const char* when) noexcept;

// Where an instruction addresses a global RIP-relatively: only when the anchor
// bytes match does the displacement resolve to a trusted address (sites.hpp).
uintptr_t anchor_target(uint32_t rva, const uint8_t* opcode, size_t op_len, uint8_t disp_off,
                        uint8_t ins_len) noexcept
{
    const uintptr_t base = core::image().base;
    uint8_t bytes[16]{};
    if (!core::guarded_copy(bytes, base + rva, sizeof bytes))
        return 0;
    if (std::memcmp(bytes, opcode, op_len) != 0)
        return 0;
    int32_t disp = 0;
    std::memcpy(&disp, bytes + disp_off, sizeof disp);
    return base + rva + ins_len + disp;
}

// --- engine frame-time clamp (10a, 09a q5 §2) ----------------------------------------------
// GameTimeChannel_Advance clamps the raw frame time to [floor, 1/15 s] BEFORE multiplying by
// the time scale. floor is f32[0x6847660] (0.333 ms, written at init) in regime A and
// f32[0x6849844] (1/refresh setting) in regime B; the regime is u8[0x7453CC0]. The released
// pass's scale must divide by the same clamped frame time, or each pass advances
// clamp(real)/real x the slice (8x at 240 fps in regime B with a 30 Hz refresh setting).
// The globals are trusted only when the init stores that write them match this build.
constexpr float kFrameCap = 0.06666667f; // f32 0x3D888889 @ 0x6159EC0
constexpr uint8_t kFloorAInit[] = {0xC7, 0x05};       // mov dword [rip+disp], imm32 @ 0x2226190
constexpr uint8_t kRegimeInit[] = {0x0F, 0x94, 0x05}; // sete byte [rip+disp] @ 0x22261A2
constexpr uint32_t kFloorBRva = 0x0684'9844;

struct FrameClamp {
    bool ok = false;
    uintptr_t floor_a = 0, floor_b = 0, regime = 0;
};

const FrameClamp& frame_clamp() noexcept
{
    static const FrameClamp fc = [] {
        FrameClamp c;
        c.floor_a = anchor_target(0x0222'6190, kFloorAInit, sizeof kFloorAInit, 2, 10);
        c.regime = anchor_target(0x0222'61A2, kRegimeInit, sizeof kRegimeInit, 3, 7);
        c.ok = c.floor_a == core::image().base + 0x0684'7660 &&
               c.regime == core::image().base + 0x0745'3CC0;
        if (c.ok)
            c.floor_b = core::image().base + kFloorBRva;
        return c;
    }();
    return fc;
}

// The floor the engine applies to this pass's raw frame time, or 0 when unknown.
float frame_floor(uint8_t* regime_out = nullptr) noexcept
{
    const FrameClamp& c = frame_clamp();
    if (!c.ok)
        return 0.0f;
    uint8_t regime = 0;
    float floor = 0.0f;
    if (!core::guarded_copy(&regime, c.regime, 1))
        return 0.0f;
    if (!core::guarded_copy(&floor, regime ? c.floor_b : c.floor_a, sizeof floor))
        return 0.0f;
    if (regime_out)
        *regime_out = regime;
    return floor > 0.0f && floor < kFrameCap ? floor : 0.0f;
}

} // namespace

namespace {

DWORD WINAPI watchdog_thread(void*)
{
    // Observation only. The earlier rescues (waking every worker, signalling the batch
    // event, running or "completing" the batch job from here) were withdrawn: they could
    // run a job twice, swallow the game's own wake signal, and never fixed the stall.
    while (g_watchdog_run.load(std::memory_order_relaxed)) {
        Sleep(100);
        if (!g_release.load(std::memory_order_acquire)) {
            static ULONGLONG stuck_since = 0;
            const ULONGLONG end = g_rel_end_ms.load(std::memory_order_relaxed);
            const ULONGLONG now = GetTickCount64();
            // 2026-12-16 22:28 (studio camera): the photo saved, then the main thread sat in
            // WorldSys_Execute (0x5098940) until the game's hang watchdog, with the +3A50
            // gate short on every pass of the shot. For 20 s after the shot, a world that
            // stops gets the same rescue as during the shot (the game's own gate fns).
            if (end && now - end < 20000 && timeflow_ms_since_pass() > 300) {
                static ULONGLONG s_logged_end = 0;
                if (s_logged_end != end) {
                    s_logged_end = end;
                    PSP_WARN("after the shot: no world pass for %llu ms, %llu ms after the "
                             "release ended",
                             static_cast<unsigned long long>(timeflow_ms_since_pass()),
                             static_cast<unsigned long long>(now - end));
                    dump_main_steps("after the shot (world stopped)");
                }
                timeflow_stall_rescue(true);
            }
            if (!end || now - end > 10000 || g_post_logged.load(std::memory_order_relaxed)) {
                stuck_since = 0;
                continue;
            }
            uint64_t sm = 0;
            uint32_t c[5]{};
            bool waiter = false;
            if (core::guarded_copy(&sm, core::image().base + 0x07C1'7A00, 8) && sm &&
                core::guarded_copy(c, sm, sizeof c))
                for (uint32_t v : c)
                    waiter |= (v & 0x8000'0000u) != 0;
            if (!waiter) {
                stuck_since = 0;
                continue;
            }
            if (!stuck_since)
                stuck_since = now;
            if (now - stuck_since < 1500)
                continue;
            g_post_logged.store(true, std::memory_order_relaxed);
            PSP_WARN("after the shot: busy counters %08X %08X %08X %08X %08X held %llu ms, %llu "
                     "ms after the release ended",
                     c[0], c[1], c[2], c[3], c[4],
                     static_cast<unsigned long long>(now - stuck_since),
                     static_cast<unsigned long long>(now - end));
            watch_unmatched("after the shot");
            dump_main_steps("after the shot");
            timeflow_dump_lanes("after the shot");
            timeflow_dump_all_threads();
            continue;
        }
        const ULONGLONG since = timeflow_ms_since_pass();
        if (since < 1000 || g_wd_logged.exchange(true))
            continue;
        PSP_WARN("time: no world pass for %llu ms during a released pass",
                 static_cast<unsigned long long>(since));
        trace_summary("at the stall watchdog");
        watch_print("at the stall watchdog");
        watch_unmatched("at the stall watchdog");
        camstep_print("at the stall watchdog");
        {
            uint64_t g = 0;
            uint8_t slots[0x160]{};
            core::guarded_copy(&g, core::image().base + 0x093F'35D8, 8);
            core::guarded_copy(slots, g + 0x38F8, sizeof slots);
            uint16_t c0, c1, c2, c3;
            std::memcpy(&c0, slots + 0x08, 2);
            std::memcpy(&c1, slots + 0x78, 2);
            std::memcpy(&c2, slots + 0xE8, 2);
            std::memcpy(&c3, slots + 0x158, 2);
            PSP_INFO("barriers at the stall: +3900 %u +3970 %u +39E0 %u +3A50 %u", c0, c1, c2, c3);
            // 05s: six step bodies gate on the hold bytes; one of them (0x3D756D0) defers
            // whenever g_GameTimeMenuPause (0xABBE2E1) is set, which a released pass leaves alone.
            uint8_t paused = 0, menu = 0, flags = 0, tslock = 0, mgr_state = 0;
            uint64_t mgr = 0;
            const uintptr_t b = core::image().base;
            core::guarded_copy(&paused, b + 0x0ABB'E2E0, 1);
            core::guarded_copy(&menu, b + 0x0ABB'E2E1, 1);
            core::guarded_copy(&flags, b + 0x0744'6278, 1);
            core::guarded_copy(&tslock, b + 0x098F'8278, 1);
            core::guarded_copy(&mgr, b + 0x0A02'D000, 8);
            if (mgr)
                core::guarded_copy(&mgr_state, mgr, 1);
            // 2026-12-16 live run: after the barrier rescue the update thread waited in the
            // render hand-off while a worker sat in step body 0x3D96050 -> 0x2BB54F0, which
            // waits on five per-thread busy counters of *(0x7C17A00) (+i*4, bit 31 = waiter).
            {
                uint64_t sm = 0;
                uint32_t c[5]{};
                if (core::guarded_copy(&sm, b + 0x07C1'7A00, 8) && sm &&
                    core::guarded_copy(c, sm, sizeof c))
                    PSP_INFO("busy counters at the stall: %08X %08X %08X %08X %08X",
                             c[0], c[1], c[2], c[3], c[4]);
            }
            PSP_INFO("hold bytes at the stall: paused %u menu pause %u pause flags %02X "
                     "time-scale lock %u photo manager state %u",
                     paused, menu, flags, tslock, mgr_state);
            // The frame context that feeds the +0x39D8 barrier (0x2097690 begins it).
            uint64_t fc = 0, slot = 0;
            uint8_t mode = 0, busy = 0, flag = 0;
            uint32_t cap = 0, head = 0, tail = 0;
            uint16_t calls = 0;
            core::guarded_copy(&fc, core::image().base + 0x0997'5A40, 8);
            if (fc) {
                core::guarded_copy(&mode, fc, 1);
                core::guarded_copy(&busy, fc + 0x11, 1);
                core::guarded_copy(&slot, fc + 0x18, 8);
                core::guarded_copy(&cap, fc + 0x28, 4);
                core::guarded_copy(&head, fc + 0x2C, 4);
                core::guarded_copy(&tail, fc + 0x30, 4);
                core::guarded_copy(&calls, fc + 0x8070, 2);
                core::guarded_copy(&flag, fc + 0x8060, 1);
                PSP_INFO("frame context at the stall: 0x%llX mode %u busy %u target %s ring %u/%u "
                         "(cap %u) end calls %u flag %u",
                         static_cast<unsigned long long>(fc), mode, busy,
                         slot == g + 0x39D8 ? "the +39D8 barrier" : "other", head, tail, cap,
                         calls, flag);
            }
        }
        if (kStallDiag)
            dump_main_steps("at the stall watchdog");
        timeflow_dump_jobs("at the stall watchdog");
        timeflow_dump_lanes("at the stall watchdog");
    }
    return 0;
}

// What a released pass changed, put back at the start of the next pass. The hold stays
// open for the whole game update that follows the time module (scripts, physics, people
// and vehicles check the same bytes later in the update); putting it back right after the
// module advanced only the clocks, so lights moved while everything else stood still.
struct Held {
    bool active = false;
    bool have = false;
    uint8_t latch = 0, bits = 0;
    bool have_scale = false;
    float channels[kChannels] = {};
    uint8_t scale_lock = 0;
};
Held g_held;

void restore_held(const Resolved& r) noexcept
{
    if (!g_held.active)
        return;
    g_held.active = false;
    if (g_held.have_scale) {
        core::guarded_store(r.time_scale, g_held.channels, sizeof g_held.channels);
        core::guarded_store(r.time_scale_lock, &g_held.scale_lock, 1);
    }
    if (g_held.have && g_hold_wanted) {
        // Put photo mode's hold back only where the game left our zero alone. If the game
        // changed a byte meanwhile (photo mode closing clears the latch), its value wins:
        // restoring ours would freeze the world after exit.
        uint8_t now_latch = 0, now_bits = 0;
        if (core::guarded_copy(&now_latch, r.held_latch, 1) && now_latch == 0)
            core::guarded_store(r.held_latch, &g_held.latch, 1);
        if (core::guarded_copy(&now_bits, r.pause_bits, 1) && now_bits == 0)
            core::guarded_store(r.pause_bits, &g_held.bits, 1);
    }
}

// The module advances the world only when the held latch, the pause bits and the
// pause mirror are all clear (sites.hpp). Photo mode holds with the latch and the
// pause bits. The mirror is refreshed from the pause flag at the top of the call
// and the latch is re-set only by the one-frame set latch, both 0 in photo mode.
// Off: the in-car stall happens after the FIRST released pass, before a second pass
// could ever be affected (the 13:02 run made exactly one pass), so this did not fix it.
constexpr bool kKeepHoldAcrossPasses = false;

uint64_t time_module_detour()
{
    pose_service(); // the game update thread: the only place the anim-rate call is safe
    const Resolved& r = resolved();
    g_update_tid.store(GetCurrentThreadId(), std::memory_order_relaxed);
    g_last_pass_ms.store(GetTickCount64(), std::memory_order_relaxed);
    // Between two released passes the hold stays open: putting photo mode's latch and
    // pause bits back at the top of every pass (and clearing them again a moment later)
    // let world jobs still running from the last pass see the world held mid-step. In a
    // vehicle those steps outlive the frame, and a step that sees the hold never reports
    // done (WorldSys_NotifyStepDone 0x4E53A50), so the batch launched for it
    // (WorldSys_Launch 0x509B3E0, +0x48 += 1) waits forever: the in-car stall, caught by a
    // write watch on the batch's pending count. The originals are put back once, when the
    // release ends.
    const bool continuing =
        kKeepHoldAcrossPasses && g_release.load(std::memory_order_acquire) && g_held.active;
    if (!continuing)
        restore_held(r);
    if (!g_release.load(std::memory_order_acquire))
        return g_orig();
    // Photo mode asking to close: its one-frame clear latch is set before the pass.
    uint8_t clear = 0;
    g_hold_wanted = !(r.pause_latch_clear && core::guarded_copy(&clear, r.pause_latch_clear, 1) && clear);
    if (!g_hold_wanted)
        PSP_INFO("time: photo mode closing during a long exposure; its hold is not put back");
    Held held;
    if (continuing) {
        // Keep photo mode's originals from the first pass; what is there now is our zero.
        held = g_held;
        held.active = false;
    } else {
        held.have = core::guarded_copy(&held.latch, r.held_latch, 1) &&
                    core::guarded_copy(&held.bits, r.pause_bits, 1);
        held.have_scale = r.time_scale && r.time_scale_lock &&
                          core::guarded_copy(held.channels, r.time_scale, sizeof held.channels) &&
                          core::guarded_copy(&held.scale_lock, r.time_scale_lock, 1);
    }
    if (held.have) {
        const uint8_t zero = 0;
        core::guarded_store(r.held_latch, &zero, 1);
        core::guarded_store(r.pause_bits, &zero, 1);
    }
    const float slice = g_slice.load(std::memory_order_relaxed);
    if (slice > 0.0f && r.render_clock) {
        float real_dt = 0.0f;
        core::guarded_copy(&real_dt, r.render_clock + 0x0C, sizeof real_dt);
        if (real_dt > 0.0005f && real_dt < 0.5f) {
            const double want = slice + g_carry;
            // Divide by the frame time the engine will really scale (clamped, see frame_floor),
            // not the raw one; without the clamp globals the old raw formula stays.
            double eff = real_dt;
            if (const float floor = frame_floor(); floor > 0.0f)
                eff = std::clamp<double>(real_dt, floor, kFrameCap);
            const double sc = want / eff;
            g_scale.store(static_cast<float>(sc < kMinScale ? kMinScale : (sc > 12.0 ? 12.0 : sc)),
                          std::memory_order_relaxed);
        }
    }
    if (held.have_scale) {
        float want[kChannels];
        const float sc = g_scale.load(std::memory_order_relaxed);
        for (float& c : want)
            c = sc;
        const uint8_t zero = 0;
        core::guarded_store(r.time_scale_lock, &zero, 1);
        core::guarded_store(r.time_scale, want, sizeof want);
    }
    const uint64_t result = g_orig();
    if (r.main_clock) {
        float advanced = 0.0f;
        if (core::guarded_copy(&advanced, r.main_clock + 0x0C, sizeof advanced) &&
            advanced >= 0.0f && advanced < 2.0f) {
            g_game_ns.fetch_add(static_cast<uint64_t>(advanced * 1e9), std::memory_order_relaxed);
            if (slice > 0.0f) {
                const double c = g_carry + slice - advanced;
                g_carry = c > slice ? slice : (c < -slice ? -slice : c);
                // Pass log (pass 11): what this pass really advanced against the slice
                // asked for, and the carry feeding the next one - the numbers that expose
                // "sometimes too long". First 16 passes and every 64th after.
                const uint32_t n = g_released_passes.load(std::memory_order_relaxed) + 1;
                if (n <= 16 || (n % 64u) == 0)
                    PSP_INFO("pass %u: slice %.6f advanced %.6f carry %+.6f",
                             n, slice, advanced, g_carry);
            }
        }
    }
    if (held.have)
        g_released_passes.fetch_add(1, std::memory_order_relaxed);
    held.active = held.have || held.have_scale;
    g_held = held;
    return result;
}


// --- task-batch job trace ---------------------------------------------------
// Follows the AI task batch's one job per pass from the kick (0x05098A70: +0x48 += 1,
// then one submit) through the submit (0x000548C0) to the job body (0x0500A0F0, reached
// through the 8-byte thunk 0x0258D740 that loads the batch from the job's userdata). In a
// vehicle the update waits on a job that sits in no queue and no pool slot; the trace says
// whether the submit ran, what it returned, and whether (and where) the body ran.
// Read-only: every detour calls straight through.
namespace bytes_trace {
constexpr uint8_t kick[] = {0x48, 0x81, 0xEC, 0x88, 0x00, 0x00, 0x00, 0xC5, 0xF8, 0x57, 0xC0};
constexpr uint8_t submit[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                              0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x38};
constexpr uint8_t body[] = {0x8B, 0x41, 0x3C, 0x89, 0x81, 0xB0, 0x00, 0x00, 0x00};
constexpr uint8_t wait[] = {0x56, 0x48, 0x83, 0xEC, 0x20, 0x8B, 0x41, 0x48, 0x85, 0xC0};
} // namespace bytes_trace

using Trace6Fn = uint64_t(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
Trace6Fn* g_kick_orig = nullptr;
Trace6Fn* g_submit_orig = nullptr;
Trace6Fn* g_body_orig = nullptr;
Trace6Fn* g_wait_orig = nullptr;
// The batch a thread is waiting on right now (0x05098940: wait on +0x50 while +0x48 is
// non-zero, then re-kick through the vtable's +0x40 slot), with its vtable and that slot.
std::atomic<uint64_t> g_tr_wait_batch{0}, g_tr_wait_vt{0}, g_tr_wait_slot{0};
std::atomic<uint32_t> g_tr_wait_pending{0}, g_tr_wait_tid{0};
thread_local int t_in_kick = 0;
std::atomic<uint32_t> g_tr_kicks{0}, g_tr_submits{0}, g_tr_bodies{0}, g_tr_lines{0};
std::atomic<uint64_t> g_tr_last_ret{0};
constexpr uint32_t kTraceLines = 400;

bool trace_line_ok() noexcept
{
    return g_release.load(std::memory_order_relaxed) &&
           g_tr_lines.fetch_add(1, std::memory_order_relaxed) < kTraceLines;
}

uint32_t pending_of(uint64_t batch) noexcept
{
    uint32_t v = 0;
    if (batch)
        core::guarded_copy(&v, batch + 0x48, sizeof v);
    return v;
}

uint64_t kick_detour(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6)
{
    const uint32_t n = g_tr_kicks.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint32_t before = pending_of(a1);
    ++t_in_kick;
    const uint64_t r = g_kick_orig(a1, a2, a3, a4, a5, a6);
    --t_in_kick;
    if (trace_line_ok()) {
        uint8_t mode = 0;
        core::guarded_copy(&mode, a1 + 0x5C, 1);
        PSP_INFO("jobtrace: kick #%u tid %lu batch 0x%llX pending %08X -> %08X mode %u",
                 n, GetCurrentThreadId(), static_cast<unsigned long long>(a1), before,
                 pending_of(a1), mode);
    }
    return r;
}

uint64_t submit_detour(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6)
{
    if (!t_in_kick)
        return g_submit_orig(a1, a2, a3, a4, a5, a6);
    uint32_t desc[10]{};
    core::guarded_copy(desc, a4, sizeof desc);
    const uint64_t r = g_submit_orig(a1, a2, a3, a4, a5, a6);
    g_tr_submits.fetch_add(1, std::memory_order_relaxed);
    g_tr_last_ret.store(r, std::memory_order_relaxed);
    if (trace_line_ok()) {
        uint32_t out[4]{};
        core::guarded_copy(out, a2, sizeof out);
        PSP_INFO("jobtrace: submit from kick tid %lu ret 0x%llX a1 0x%llX a2 0x%llX "
                 "[%08X %08X %08X %08X] a3 0x%llX desc %08X %08X | %08X %08X %08X %08X %08X %08X",
                 GetCurrentThreadId(), static_cast<unsigned long long>(r),
                 static_cast<unsigned long long>(a1), static_cast<unsigned long long>(a2),
                 out[0], out[1], out[2], out[3], static_cast<unsigned long long>(a3), desc[0],
                 desc[1], desc[2], desc[3], desc[4], desc[5], desc[6], desc[8]);
    }
    return r;
}

uint64_t body_detour(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6)
{
    const uint32_t n = g_tr_bodies.fetch_add(1, std::memory_order_relaxed) + 1;
    const uint32_t before = pending_of(a1);
    const uint64_t r = g_body_orig(a1, a2, a3, a4, a5, a6);
    if (trace_line_ok())
        PSP_INFO("jobtrace: body #%u tid %lu batch 0x%llX pending %08X -> %08X", n,
                 GetCurrentThreadId(), static_cast<unsigned long long>(a1), before,
                 pending_of(a1));
    return r;
}

uint64_t wait_detour(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6)
{
    const uintptr_t base = core::image().base;
    uint64_t vt = 0, slot = 0;
    core::guarded_copy(&vt, a1, sizeof vt);
    if (vt)
        core::guarded_copy(&slot, vt + 0x40, sizeof slot);
    const uint32_t pending = pending_of(a1);
    if (pending) {
        g_tr_wait_batch.store(a1, std::memory_order_relaxed);
        g_tr_wait_vt.store(vt ? vt - base : 0, std::memory_order_relaxed);
        g_tr_wait_slot.store(slot ? slot - base : 0, std::memory_order_relaxed);
        g_tr_wait_pending.store(pending, std::memory_order_relaxed);
        g_tr_wait_tid.store(GetCurrentThreadId(), std::memory_order_relaxed);
    }
    if (trace_line_ok())
        PSP_INFO("jobtrace: wait tid %lu batch 0x%llX vt g%llX slot40 g%llX pending %08X", GetCurrentThreadId(),
                 static_cast<unsigned long long>(a1),
                 static_cast<unsigned long long>(vt ? vt - base : 0),
                 static_cast<unsigned long long>(slot ? slot - base : 0), pending);
    const uint64_t r = g_wait_orig(a1, a2, a3, a4, a5, a6);
    if (pending)
        g_tr_wait_batch.store(0, std::memory_order_relaxed);
    return r;
}


// --- write watch on the main batch's pending count ------------------------------
// The trace showed the batch at *(0x093F35D8) gaining +0x48 = 1 between frames with no
// traced kick and no body: something else adds work to it. A hardware write watch (DR0,
// 4 bytes, writes) on that word, armed on every thread for the length of a released pass,
// records each writer's instruction pointer into a lock-free ring; the ring is printed
// from the watchdog (never from inside the exception handler).
struct WatchHit {
    uint64_t rip;
    uint32_t which; // 0: +0x48 pending count, 1: +0xB0 outstanding steps
    uint32_t tid;
    uint32_t value;
    uint64_t st[4]; // first in-image qwords on the stack (likely return addresses)
    uint64_t item;  // the busy item: rbx after the add at 0x74D31, rdi after the take at 0x48B4ACD
    int8_t dir;     // +1 add, -1 take, 0 other
    uint8_t r15b;   // at the add: 0 = the setup writes (+A8/+AC/+C5/+C6) were skipped
    uint8_t c5, c6; // the item's +0xC5/+0xC6 at the hit
    uint64_t job;   // at the add: the job JobScheduler_Submit gets (rcx)
    uint64_t r14;   // at the add: the registration's node block (links at +0x1D0/+0x210/+0x218)
    uint64_t fnode; // at the add: the frame context's frame-done node *(*(0x9975A40)+0x20)
    uint8_t phase;  // at the add: the dependency-block phase byte *(0x9FE5F68) (08d)
    uint64_t owner; // at the add: item+0x98, whose per-phase block holds the links (08d)
    uint8_t jlane, jlevel; // its +0xB (scheduler lane, g_JobSchedulerLanes stride 0x40) and +0xC
    uint64_t tick;  // QPC at the hit
};
constexpr uint32_t kWatchHits = 1024;
std::atomic<uint64_t> g_watch_addr2{0};
WatchHit g_watch_hits[kWatchHits];
std::atomic<uint32_t> g_watch_count{0};
std::atomic<uint64_t> g_watch_addr{0};
PVOID g_watch_veh = nullptr;

LONG CALLBACK watch_handler(EXCEPTION_POINTERS* ep)
{
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP)
        return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = ep->ContextRecord;
    if (!(c->Dr6 & 3) || !g_watch_addr.load(std::memory_order_relaxed))
        return EXCEPTION_CONTINUE_SEARCH;
    const uint32_t which = (c->Dr6 & 1) ? 0 : 1;
    const uint32_t i = g_watch_count.fetch_add(1, std::memory_order_relaxed);
    if (i < kWatchHits) {
        WatchHit& h = g_watch_hits[i];
        h.rip = c->Rip;
        h.which = which;
        h.tid = GetCurrentThreadId();
        h.value = *reinterpret_cast<const volatile uint32_t*>(
            which ? g_watch_addr2.load() : g_watch_addr.load());
        const uint64_t lo = core::image().base, hi = lo + 0x0B06'D000;
        h.item = 0;
        h.r15b = 0xFF;
        h.job = 0;
        h.r14 = h.fnode = 0;
        h.phase = 0xEE;
        h.owner = 0;
        h.jlane = h.jlevel = 0xEE;
        {
            LARGE_INTEGER q;
            QueryPerformanceCounter(&q);
            h.tick = static_cast<uint64_t>(q.QuadPart);
        }
        h.dir = 0;
        if (c->Rip == lo + 0x0074'D31) {
            h.item = c->Rbx;
            h.dir = 1;
            h.r15b = static_cast<uint8_t>(c->R15);
            h.job = c->Rcx;
            h.r14 = c->R14;
            h.phase = *reinterpret_cast<volatile uint8_t*>(lo + 0x09FE'5F68);
            h.owner = *reinterpret_cast<volatile uint64_t*>(c->Rbx + 0x98);
            {
                const uint64_t fc = *reinterpret_cast<volatile uint64_t*>(lo + 0x0997'5A40);
                h.fnode = fc ? *reinterpret_cast<volatile uint64_t*>(fc + 0x20) : 0;
            }
            h.jlane = *reinterpret_cast<volatile uint8_t*>(c->Rcx + 0xB);
            h.jlevel = *reinterpret_cast<volatile uint8_t*>(c->Rcx + 0xC);
        } else if (c->Rip == lo + 0x048B'4ACD) {
            h.item = c->Rdi;
            h.dir = -1;
        }
        h.c5 = h.c6 = 0xEE;
        if (h.item) {
            // Heap reads inside the VEH: the item was just touched by this thread.
            h.c5 = *reinterpret_cast<volatile uint8_t*>(h.item + 0xC5);
            h.c6 = *reinterpret_cast<volatile uint8_t*>(h.item + 0xC6);
        }
        const auto* sp = reinterpret_cast<const uint64_t*>(c->Rsp);
        uint32_t n = 0;
        for (uint32_t k = 0; k < 64 && n < 4; ++k)
            if (sp[k] >= lo && sp[k] < hi)
                h.st[n++] = sp[k] - lo;
        for (; n < 4; ++n)
            h.st[n] = 0;
    }
    c->Dr6 = 0;
    return EXCEPTION_CONTINUE_EXECUTION;
}

void watch_set_all(uint64_t addr, uint64_t addr2) noexcept
{
    const DWORD me = GetCurrentThreadId();
    const DWORD pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return;
    THREADENTRY32 te{};
    te.dwSize = sizeof te;
    int armed = 0;
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == me)
            continue;
        HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT,
                               FALSE, te.th32ThreadID);
        if (!th)
            continue;
        if (SuspendThread(th) != static_cast<DWORD>(-1)) {
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_DEBUG_REGISTERS;
            if (GetThreadContext(th, &ctx)) {
                ctx.Dr0 = addr;
                ctx.Dr1 = addr2;
                // L0/L1 on, RW = 01 (write), LEN = 11 (4 bytes); off clears those fields.
                uint64_t dr7 = ctx.Dr7 & ~0x00FF000Full;
                if (addr)
                    dr7 |= 0x1ull | (0x1ull << 16) | (0x3ull << 18);
                if (addr2)
                    dr7 |= 0x4ull | (0x1ull << 20) | (0x3ull << 22);
                ctx.Dr7 = dr7;
                ctx.Dr6 = 0;
                if (SetThreadContext(th, &ctx))
                    ++armed;
            }
            ResumeThread(th);
        }
        CloseHandle(th);
    }
    CloseHandle(snap);
    PSP_INFO("watch: %s the pending-count write watch on %d threads (0x%llX)",
             addr ? "armed" : "cleared", armed, static_cast<unsigned long long>(addr));
}

// 2026-12-16 22:24: with the block wait the in-car shot runs through, then the game closes
// right after the release ends with no first-chance fault at all (nothing from our VEH or
// the loader), i.e. a fast-fail or terminate rather than a crash. The DR0/DR1 write watch
// (debug registers set on ~200 threads, DR1 on a hot slot) is the prime suspect: a debug trap
// that lands where an exception cannot be dispatched ends the process silently. Off.
constexpr bool kDrWatch = false;

void watch_arm() noexcept
{
    if constexpr (!kStallDiag || !kDrWatch) // C4127: fully-constexpr condition (both off)
        return;
    // 2026-12-16 live runs: an in-car released pass leaves one item in busy counter 4 of
    // *(0x7C17A00) (u32 at +0x10), which a world step (0x3D96050 -> 0x2BB54F0) waits on
    // forever; the counter moves normally while photo mode holds the world. Watch who adds
    // to and takes from counters 4 (DR0) and 3 (DR1) during the pass.
    uint64_t busy = 0;
    if (!core::guarded_copy(&busy, core::image().base + 0x07C1'7A00, sizeof busy) || !busy)
        return;
    if (!g_watch_veh)
        g_watch_veh = AddVectoredExceptionHandler(1, &watch_handler);
    g_watch_count.store(0, std::memory_order_relaxed);
    // 08b probe 2: DR1 now watches the frame context's frame-done slot *(0x9975A40)+0x20:
    // who swaps it to the next frame's node, and when relative to the stranded add.
    uint64_t fc = 0;
    core::guarded_copy(&fc, core::image().base + 0x0997'5A40, sizeof fc);
    const uint64_t second = fc ? fc + 0x20 : busy + 0x0C;
    g_watch_addr2.store(second, std::memory_order_release);
    g_watch_addr.store(busy + 0x10, std::memory_order_release);
    PSP_INFO("watch: busy counters 0x%llX (DR0 counter 4), DR1 %s 0x%llX",
             static_cast<unsigned long long>(busy), fc ? "frame-done slot" : "counter 3",
             static_cast<unsigned long long>(second));
    watch_set_all(busy + 0x10, second);
}

void watch_print(const char* when) noexcept
{
    if (!kStallDiag)
        return;
    const uintptr_t base = core::image().base;
    const uintptr_t end = base + 0x0B06'D000;
    const uint32_t n = std::min(g_watch_count.load(), kWatchHits);
    PSP_INFO("watch %s: %u writes (48 = busy counter 4, B0 = busy counter 3)", when,
             g_watch_count.load());
    for (uint32_t i = 0; i < n; ++i) {
        const WatchHit& h = g_watch_hits[i];
        const bool g = h.rip >= base && h.rip < end;
        PSP_INFO("watch %s: #%u %s tid %lu rip %s0x%llX value %08X stack g%llX g%llX g%llX g%llX",
                 when, i, h.which ? "fd" : "c4", static_cast<unsigned long>(h.tid), g ? "g" : "",
                 static_cast<unsigned long long>(g ? h.rip - base : h.rip), h.value,
                 static_cast<unsigned long long>(h.st[0]), static_cast<unsigned long long>(h.st[1]),
                 static_cast<unsigned long long>(h.st[2]), static_cast<unsigned long long>(h.st[3]));
    }
}

// --- dependency-block flush (0x4E6F680, 08d) ---------------------------------------
// The only caller, job body 0x48B4840, flushes item+0x98's block for the CURRENT phase
// (*(0x9FE5F68) picks the block in 0x4E6F6F0). Counts flushes per owner during released
// passes and the phase each ran in, to see whether the stranded item's block is ever flushed.
constexpr uint8_t kFlushBytes[] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48, 0x8D, 0x54};
using FlushFn = void(uint64_t);
FlushFn* g_flush_orig = nullptr;
struct FlushRec {
    std::atomic<uint64_t> owner;
    std::atomic<uint32_t> n;
    std::atomic<uint8_t> phase;
    std::atomic<uint64_t> tick; // QPC of the last flush
};
FlushRec g_flush_tab[1024];
std::atomic<uint32_t> g_flush_total{0}, g_flush_lines{0};

FlushRec* flush_slot(uint64_t owner, bool make) noexcept
{
    uint32_t h = static_cast<uint32_t>((owner >> 4) * 2654435761u) & 1023u;
    for (uint32_t k = 0; k < 1024; ++k, h = (h + 1) & 1023u) {
        uint64_t cur = g_flush_tab[h].owner.load(std::memory_order_acquire);
        if (cur == owner)
            return &g_flush_tab[h];
        if (cur == 0) {
            if (!make)
                return nullptr;
            if (g_flush_tab[h].owner.compare_exchange_strong(cur, owner) || cur == owner)
                return &g_flush_tab[h];
        }
    }
    return nullptr;
}

uint32_t flush_count_for(uint64_t owner) noexcept
{
    FlushRec* r = owner ? flush_slot(owner, false) : nullptr;
    return r ? r->n.load() : 0;
}

uint64_t flush_last_tick_for(uint64_t owner) noexcept
{
    FlushRec* r = owner ? flush_slot(owner, false) : nullptr;
    return r ? r->tick.load() : 0;
}

uint32_t flush_last_phase_for(uint64_t owner) noexcept
{
    FlushRec* r = owner ? flush_slot(owner, false) : nullptr;
    return r ? r->phase.load() : 0xEE;
}

void flush_detour(uint64_t owner)
{
    if (g_release.load(std::memory_order_acquire) && owner) {
        uint8_t ph = 0xEE;
        core::guarded_copy(&ph, core::image().base + 0x09FE'5F68, 1);
        g_flush_total.fetch_add(1, std::memory_order_relaxed);
        if (FlushRec* r = flush_slot(owner, true)) {
            r->n.fetch_add(1, std::memory_order_relaxed);
            r->phase.store(ph, std::memory_order_relaxed);
            LARGE_INTEGER q;
            QueryPerformanceCounter(&q);
            r->tick.store(static_cast<uint64_t>(q.QuadPart), std::memory_order_relaxed);
        }
        if (g_flush_lines.fetch_add(1, std::memory_order_relaxed) < 6)
            PSP_INFO("flush: released pass, owner 0x%llX phase %u",
                     static_cast<unsigned long long>(owner), ph);
    }
    g_flush_orig(owner);
}

// --- job-body runs per node (released passes) --------------------------------------
// 2026-12-16 21:55: in the stranded registration block the flush job node (r14+0x140,
// 0x48B4840) had pending 0xFFFF (one release too many) and the counter-take node (r14+0x1C8,
// 0x48B4A80) had pending 0 but never ran. Count entries of both job bodies per node, with
// the first two thread ids, to see a double run or a take that was released and lost.
constexpr uint8_t kFlushJobBytes[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                                      0x56, 0x57, 0x55, 0x53, 0xB8, 0x88, 0x67, 0x01};
constexpr uint8_t kTakeJobBytes[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56,
                                     0x57, 0x53, 0x48, 0x83, 0xEC, 0x28};
using JobBodyFn = uint8_t(uint64_t);
JobBodyFn* g_flushjob_orig = nullptr;
JobBodyFn* g_takejob_orig = nullptr;
struct RunRec {
    std::atomic<uint64_t> node;
    std::atomic<uint32_t> n;
    std::atomic<uint32_t> tid0, tid1;
};
// 65536 slots, at most 64 probes: this runs inside hot game job bodies, and a full table
// scanned end to end on every job (4096 probes) slowed the game into its hang watchdog.
constexpr uint32_t kRunTab = 65536;
RunRec g_run_tab[kRunTab];

RunRec* run_slot(uint64_t node, bool make) noexcept
{
    uint32_t h = static_cast<uint32_t>((node >> 3) * 2654435761u) & (kRunTab - 1);
    for (uint32_t k = 0; k < 64; ++k, h = (h + 1) & (kRunTab - 1)) {
        uint64_t cur = g_run_tab[h].node.load(std::memory_order_acquire);
        if (cur == node)
            return &g_run_tab[h];
        if (cur == 0) {
            if (!make)
                return nullptr;
            if (g_run_tab[h].node.compare_exchange_strong(cur, node) || cur == node)
                return &g_run_tab[h];
        }
    }
    return nullptr;
}

bool in_post_window() noexcept
{
    if (g_release.load(std::memory_order_acquire))
        return true;
    const ULONGLONG end = g_rel_end_ms.load(std::memory_order_relaxed);
    return end && GetTickCount64() - end < 20000;
}

void run_note(uint64_t node) noexcept
{
    if (!in_post_window())
        return;
    if (RunRec* r = run_slot(node, true)) {
        const uint32_t k = r->n.fetch_add(1, std::memory_order_relaxed);
        if (k == 0)
            r->tid0.store(GetCurrentThreadId(), std::memory_order_relaxed);
        else if (k == 1)
            r->tid1.store(GetCurrentThreadId(), std::memory_order_relaxed);
    }
}

void run_print(const char* when, const char* what, uint64_t node) noexcept
{
    RunRec* r = run_slot(node, false);
    PSP_INFO("watch %s: %s node 0x%llX ran %u time(s) (threads %u, %u)", when, what,
             static_cast<unsigned long long>(node), r ? r->n.load() : 0u,
             r ? r->tid0.load() : 0u, r ? r->tid1.load() : 0u);
}

uint8_t flushjob_detour(uint64_t node)
{
    run_note(node);
    return g_flushjob_orig(node);
}

constexpr uint8_t kCompJobBytes[] = {0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x30};
JobBodyFn* g_compjob_orig = nullptr;

uint8_t compjob_detour(uint64_t node)
{
    run_note(node);
    return g_compjob_orig(node);
}

uint8_t takejob_detour(uint64_t node)
{
    run_note(node);
    return g_takejob_orig(node);
}

// Busy items added during the pass and never taken back, with what they hold.
void watch_unmatched(const char* when) noexcept
{
    const uint32_t n = std::min(g_watch_count.load(), kWatchHits);
    const uintptr_t base = core::image().base;
    int shown = 0;
    for (uint32_t i = 0; i < n && shown < 6; ++i) {
        const WatchHit& a = g_watch_hits[i];
        if (a.dir != 1 || !a.item)
            continue;
        int bal = 0;
        for (uint32_t k = 0; k < n; ++k)
            if (g_watch_hits[k].item == a.item)
                bal += g_watch_hits[k].dir;
        bool first = true;
        for (uint32_t k = 0; k < i; ++k)
            if (g_watch_hits[k].item == a.item && g_watch_hits[k].dir == 1)
                first = false;
        if (bal <= 0 || !first)
            continue;
        ++shown;
        uint64_t w[16]{};
        core::guarded_copy(w, a.item + 0x240, sizeof w);
        uint32_t lane = 0;
        uint8_t c5 = 0, c6 = 0, d2 = 0;
        core::guarded_copy(&lane, a.item + 0x68, 4);
        core::guarded_copy(&c5, a.item + 0xC5, 1);
        core::guarded_copy(&c6, a.item + 0xC6, 1);
        core::guarded_copy(&d2, a.item + 0xD2, 1);
        auto rel = [&](uint64_t v) -> unsigned long long {
            return (v >= base && v < base + 0x0B06'D000) ? v - base : v;
        };
        {
            LARGE_INTEGER f, q;
            QueryPerformanceFrequency(&f);
            QueryPerformanceCounter(&q);
            const uint64_t last = g_watch_hits[n - 1].tick;
            PSP_INFO("watch %s: at its add r15b %u c5 %u c6 %u; job 0x%llX scheduler lane %u "
                     "level %u; added %lld ms before the last watched write, %lld ms before now",
                     when, a.r15b, a.c5, a.c6, static_cast<unsigned long long>(a.job), a.jlane,
                     a.jlevel,
                     static_cast<long long>((last - a.tick) * 1000 / f.QuadPart),
                     static_cast<long long>((q.QuadPart - a.tick) * 1000 / f.QuadPart));
            // That lane's header and rings, wherever it is (the lane dump covers 0..3 only).
            const uintptr_t lanes = core::image().base + 0x071B'FD00;
            uint64_t hdr[8]{};
            core::guarded_copy(hdr, lanes + a.jlane * 0x40ull, sizeof hdr);
            PSP_INFO("watch %s: lane %u header %llX %llX %llX %llX %llX %llX %llX %llX", when,
                     a.jlane, hdr[0], hdr[1], hdr[2], hdr[3], hdr[4], hdr[5], hdr[6], hdr[7]);
            uint64_t jw[8]{};
            core::guarded_copy(jw, a.job, sizeof jw);
            PSP_INFO("watch %s: job now %llX %llX %llX %llX %llX %llX %llX %llX", when, jw[0],
                     jw[1], jw[2], jw[3], jw[4], jw[5], jw[6], jw[7]);
            // The job's dependency links (0x0074780): successor lists at +0x1D0 (count byte
            // +0x1D2) and +0x218 (count byte +0x21A), and its completion job at +0x210
            // (handler 0x48B4B20, pending word +0x218). Each linked job's fn and pending word
            // (+8) say which one is still waiting and on what.
            const uintptr_t ib = core::image().base;
            auto rv = [&](uint64_t v) -> unsigned long long {
                return (v >= ib && v < ib + 0x0B06'D000) ? v - ib : v;
            };
            uint64_t dl[16]{};
            core::guarded_copy(dl, a.r14 + 0x1D0, sizeof dl);
            {
                uint64_t fc = 0, fnow = 0, fw[3]{}, aw[3]{};
                core::guarded_copy(&fc, ib + 0x0997'5A40, 8);
                if (fc)
                    core::guarded_copy(&fnow, fc + 0x20, 8);
                core::guarded_copy(fw, fnow, sizeof fw);
                core::guarded_copy(aw, a.fnode, sizeof aw);
                {
                uint8_t ph_now = 0xEE;
                core::guarded_copy(&ph_now, ib + 0x09FE'5F68, 1);
                PSP_INFO("watch %s: phase byte at the add %u, now %u; owner (item+0x98) 0x%llX; "
                         "flushes of that owner during the pass: %u (last at phase %u)",
                         when, a.phase, ph_now, static_cast<unsigned long long>(a.owner),
                         flush_count_for(a.owner), flush_last_phase_for(a.owner));
                const uint64_t lt = flush_last_tick_for(a.owner);
                LARGE_INTEGER fq;
                QueryPerformanceFrequency(&fq);
                if (lt)
                    PSP_INFO("watch %s: owner's last flush was %lld us %s the add", when,
                             static_cast<long long>(
                                 (lt > a.tick ? lt - a.tick : a.tick - lt) * 1000000 / fq.QuadPart),
                             lt > a.tick ? "AFTER" : "before");
            }
            // 0x0074780's node block: each node is {fn +0, pending u16 +8, successor count
            // +0xA, lane +0xB, level +0xC, successors from +0x10}. 0x48B4A80 (the counter
            // take) is the node at +0x1C8; JobWorker_Run 0x221C1F0 snapshots a node's successor
            // list before running it, then lock-decs each and submits/enqueues at zero.
            for (uint32_t off : {0x38u, 0xE8u, 0x140u, 0x1C8u, 0x210u, 0x250u}) {
                uint64_t nw[6]{};
                if (!core::guarded_copy(nw, a.r14 + off, sizeof nw))
                    continue;
                const uint16_t pend = static_cast<uint16_t>(nw[1]);
                const uint8_t cnt = static_cast<uint8_t>(nw[1] >> 16),
                              ln = static_cast<uint8_t>(nw[1] >> 24),
                              lv = static_cast<uint8_t>(nw[1] >> 32);
                PSP_INFO("watch %s: node r14+%X fn %llX pending %u successors %u lane %u level %u "
                         "-> %llX %llX %llX %llX",
                         when, off, rv(nw[0]), pend, cnt, ln, lv, rv(nw[2]), rv(nw[3]), rv(nw[4]),
                         rv(nw[5]));
            }
            run_print(when, "flush job (r14+0x140)", a.r14 + 0x140);
            run_print(when, "counter take (r14+0x1C8)", a.r14 + 0x1C8);
            PSP_INFO("watch %s: r14 0x%llX; frame-done node at the add 0x%llX (now fn %llX "
                         "word8 %llX word10 %llX); frame-done node now 0x%llX (fn %llX word8 %llX "
                         "word10 %llX)",
                         when, static_cast<unsigned long long>(a.r14),
                         static_cast<unsigned long long>(a.fnode), rv(aw[0]), aw[1], rv(aw[2]),
                         static_cast<unsigned long long>(fnow), rv(fw[0]), fw[1], rv(fw[2]));
            }
            PSP_INFO("watch %s: job +1D0: %llX %llX %llX %llX %llX %llX %llX %llX", when,
                     rv(dl[0]), rv(dl[1]), rv(dl[2]), rv(dl[3]), rv(dl[4]), rv(dl[5]), rv(dl[6]),
                     rv(dl[7]));
            PSP_INFO("watch %s: job +210: %llX %llX %llX %llX %llX %llX %llX %llX", when,
                     rv(dl[8]), rv(dl[9]), rv(dl[10]), rv(dl[11]), rv(dl[12]), rv(dl[13]),
                     rv(dl[14]), rv(dl[15]));
            for (int k = 1; k < 16; ++k) {
                const uint64_t v = dl[k];
                if (v < 0x10000 || (v >> 47) || (v >= ib && v < ib + 0x0B06'D000))
                    continue;
                uint64_t lw[3]{};
                if (!core::guarded_copy(lw, v, sizeof lw))
                    continue;
                PSP_INFO("watch %s:   link +%X -> 0x%llX fn %llX word8 %llX word10 %llX", when,
                         0x1D0 + k * 8, static_cast<unsigned long long>(v), rv(lw[0]), lw[1],
                         rv(lw[2]));
            }
        }
        for (uint32_t k = 0; k < n; ++k)
            if (g_watch_hits[k].item == a.item)
                PSP_INFO("watch %s:   #%u %c tid %lu r15b %u c5 %u c6 %u stack g%llX g%llX", when, k,
                         g_watch_hits[k].dir > 0 ? '+' : '-',
                         static_cast<unsigned long>(g_watch_hits[k].tid), g_watch_hits[k].r15b,
                         g_watch_hits[k].c5, g_watch_hits[k].c6,
                         static_cast<unsigned long long>(g_watch_hits[k].st[0]),
                         static_cast<unsigned long long>(g_watch_hits[k].st[1]));
        PSP_INFO("watch %s: UNMATCHED item 0x%llX (balance %d, hit #%u tid %lu) lane %u c5 %u c6 %u "
                 "d2 %u stack g%llX g%llX g%llX g%llX",
                 when, static_cast<unsigned long long>(a.item), bal, i,
                 static_cast<unsigned long>(a.tid), lane, c5, c6, d2,
                 static_cast<unsigned long long>(a.st[0]), static_cast<unsigned long long>(a.st[1]),
                 static_cast<unsigned long long>(a.st[2]), static_cast<unsigned long long>(a.st[3]));
        PSP_INFO("watch %s: item +240: %llX %llX %llX %llX %llX %llX %llX %llX", when,
                 rel(w[0]), rel(w[1]), rel(w[2]), rel(w[3]), rel(w[4]), rel(w[5]), rel(w[6]),
                 rel(w[7]));
        uint64_t v0 = 0;
        core::guarded_copy(&v0, a.item, 8);
        PSP_INFO("watch %s: item vtable g%llX +260: %llX %llX %llX %llX", when, rel(v0),
                 rel(w[8]), rel(w[9]), rel(w[10]), rel(w[11]));
    }
    PSP_INFO("watch %s: %d unmatched busy item(s) listed", when, shown);
}

void watch_disarm() noexcept
{
    if (!g_watch_addr.exchange(0))
        return;
    g_watch_addr2.store(0);
    watch_set_all(0, 0);
}

void trace_install() noexcept
{
    if (!kJobTrace)
        return;
    core::hook("task batch wait (trace)", 0x0509'8940, &wait_detour, &g_wait_orig,
               std::span<const uint8_t>(bytes_trace::wait));
    core::hook("task batch kick (trace)", 0x0509'8A70, &kick_detour, &g_kick_orig,
               std::span<const uint8_t>(bytes_trace::kick));
    core::hook("job submit (trace)", 0x0005'48C0, &submit_detour, &g_submit_orig,
               std::span<const uint8_t>(bytes_trace::submit));
    core::hook("task batch body (trace)", 0x0500'A0F0, &body_detour, &g_body_orig,
               std::span<const uint8_t>(bytes_trace::body));
}

void trace_summary(const char* when) noexcept
{
    if (!kJobTrace)
        return;
    PSP_INFO("jobtrace %s: kicks %u, submits from a kick %u (last ret 0x%llX), bodies %u", when,
             g_tr_kicks.load(), g_tr_submits.load(),
             static_cast<unsigned long long>(g_tr_last_ret.load()), g_tr_bodies.load());
    if (const uint64_t b = g_tr_wait_batch.load())
        PSP_INFO("jobtrace %s: tid %lu is waiting on batch 0x%llX (vt g%llX, slot40 g%llX, "
                 "pending %08X at entry, %08X now)",
                 when, static_cast<unsigned long>(g_tr_wait_tid.load()),
                 static_cast<unsigned long long>(b),
                 static_cast<unsigned long long>(g_tr_wait_vt.load()),
                 static_cast<unsigned long long>(g_tr_wait_slot.load()), g_tr_wait_pending.load(),
                 pending_of(b));
}

// --- step-graph systems mask gate (05n) ---------------------------------------
// WorldSys_Launch (0x509B3E0) recomputes the graph's available-systems mask (u16 at
// +0x5E, one bit per system entry at +0x68 whose byte +28 is set) in its prepare
// (0x509B9E0 -> 0x509BA10), then filters deferred steps with it (0x509B890). A filtered
// step lands in skip_or_report (0x4E53A10), which for a mode-3 step returns WITHOUT
// WorldSys_NotifyStepDone, so the launch never completes and the update waits on the main
// batch forever. In a vehicle the mask lost bits during released passes (live dumps:
// 0x0F before the release, 0x0B/0x07/0x06/0x0D at the stall). During a released pass the
// main batch's mask keeps every bit it had before the release, so the game's own paths
// run and report those steps; outside a release nothing is touched.
constexpr uint8_t kPrepareBytes[] = {0x56, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0xCE,
                                     0x48, 0x81, 0xC1, 0xD8, 0x00, 0x00, 0x00};
using PrepareFn = uint64_t(uint64_t);
PrepareFn* g_prepare_orig = nullptr;
std::atomic<uint16_t> g_mask_saved{0};
std::atomic<uint32_t> g_mask_kept{0}, g_mask_lines{0};

uint64_t prepare_detour(uint64_t a1)
{
    const uint64_t r = g_prepare_orig(a1);
    uint64_t main = 0;
    if (!core::guarded_copy(&main, core::image().base + 0x093F'35D8, sizeof main) || a1 != main)
        return r;
    uint16_t mask = 0;
    if (!core::guarded_copy(&mask, a1 + 0x5E, sizeof mask))
        return r;
    if (!g_release.load(std::memory_order_acquire)) {
        g_mask_saved.store(mask, std::memory_order_relaxed);
        return r;
    }
    const uint16_t saved = g_mask_saved.load(std::memory_order_relaxed);
    const uint16_t want = static_cast<uint16_t>(mask | saved);
    if (want != mask) {
        core::guarded_store(a1 + 0x5E, &want, sizeof want);
        g_mask_kept.fetch_add(1, std::memory_order_relaxed);
    }
    if (g_mask_lines.fetch_add(1, std::memory_order_relaxed) < 40)
        PSP_INFO("steps: main batch launch during a released pass: systems mask %04X "
                 "(before the release %04X)%s",
                 mask, saved, want != mask ? "; kept the missing systems on" : "");
    return r;
}

// skip_or_report (0x4E53A10): every launch-time filter-out lands here; a mode-3 step
// returns without NotifyStepDone (05n). Logged for the main batch during a release.
constexpr uint8_t kSkipBytes[] = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x48, 0x89, 0xCE,
                                  0x48, 0x89, 0xD7};
using SkipFn = uint64_t(uint64_t, uint64_t, uint64_t);
SkipFn* g_skip_orig = nullptr;
std::atomic<uint32_t> g_skip_lines{0};

uint64_t skip_detour(uint64_t graph, uint64_t step, uint64_t acc)
{
    if (g_release.load(std::memory_order_acquire) && g_skip_lines.load() < 60) {
        uint64_t main = 0;
        core::guarded_copy(&main, core::image().base + 0x093F'35D8, sizeof main);
        if (graph == main) {
            g_skip_lines.fetch_add(1);
            uint8_t m[4]{};
            uint16_t req = 0;
            core::guarded_copy(m, step + 0xE0, 3);
            core::guarded_copy(&req, step + 0xE4, 2);
            PSP_INFO("steps: skip step 0x%llX mode %u e1 %02X e2 %02X req %04X",
                     static_cast<unsigned long long>(step), m[0], m[1], m[2], req);
        }
    }
    return g_skip_orig(graph, step, acc);
}

void dump_main_steps(const char* when) noexcept
{
    // Layout per 05o: step count +0x3C, step array +0x40 (pointers), outstanding +0xB0;
    // per step +0x70 occurrences, +0x80 owner graph, +0xCB/+0xCC dependency counters,
    // +0xCE system index, +0xE0 mode, +0xE1/+0xE2 mask triple, +0xE4 required systems,
    // +0xF0 state (0 idle, 1 parked, 2 queued, 3 re-armed), +0xF4/+0xF6/+0xF8 flags.
    const uintptr_t base = core::image().base;
    uint64_t g = 0;
    if (!core::guarded_copy(&g, base + 0x093F'35D8, sizeof g) || !g)
        return;
    uint32_t outstanding = 0, count = 0, pending = 0;
    uint16_t mask = 0;
    uint64_t table = 0;
    core::guarded_copy(&outstanding, g + 0xB0, 4);
    core::guarded_copy(&pending, g + 0x48, 4);
    core::guarded_copy(&mask, g + 0x5E, 2);
    core::guarded_copy(&count, g + 0x3C, 4);
    core::guarded_copy(&table, g + 0x40, 8);
    PSP_INFO("steps %s: graph 0x%llX pending %08X outstanding %u mask %04X steps %u", when,
             static_cast<unsigned long long>(g), pending, outstanding, mask, count);
    // All steps: a histogram of state (+0xF0), then every step not in state 0, plus the
    // steps right around them. Parked steps (state 1) wait for the per-system pump
    // (0x5561630, called from the system-done callback 0x3FB4BD0 on *(0xAB760A0)).
    uint32_t hist[5]{};
    uint32_t listed = 0;
    for (uint32_t i = 0; table && i < count && i < 1024; ++i) {
        uint64_t st = 0;
        if (!core::guarded_copy(&st, table + i * 8, 8) || !st)
            continue;
        uint8_t b[0x20]{};
        uint8_t dep[4]{};
        uint16_t occ = 0, sys = 0;
        uint64_t owner = 0;
        core::guarded_copy(b, st + 0xE0, sizeof b);
        core::guarded_copy(dep, st + 0xCB, 4);
        core::guarded_copy(&sys, st + 0xCE, 2);
        core::guarded_copy(&occ, st + 0x70, 2);
        core::guarded_copy(&owner, st + 0x80, 8);
        uint32_t state = 0;
        std::memcpy(&state, b + 0x10, 4);
        ++hist[state < 4 ? state : 4];
        if ((state != 0 || occ != 0 || dep[0] || dep[1]) && listed < 120) {
            ++listed;
            uint64_t vt = 0, fn = 0;
            core::guarded_copy(&vt, st, 8);
            core::guarded_copy(&fn, vt, 8);
            const auto rel = [&](uint64_t v) {
                return (v >= base && v < base + 0x0B06'D000) ? v - base : v;
            };
            PSP_INFO("steps %s: #%u 0x%llX mode %u state %u f4 %02X f6 %02X f8 %02X deps %u/%u "
                     "sys %u occ %u owner %s vt 0x%llX",
                     when, i, static_cast<unsigned long long>(st), b[0], state, b[0x14], b[0x16],
                     b[0x18], dep[0], dep[1], sys, occ,
                     owner == g ? "main" : (owner ? "other" : "none"),
                     static_cast<unsigned long long>(rel(vt)));
        }
    }
    // 05r: WorldSys_RunStep (0x63CD0) does lock inc word [x+8] for every header x in a
    // starting step's +0x78 list (count u8 +0x72) and the matching dec when it completes
    // (0x63ED2 sync, functor 0x2096E10 for jobs). The producers of the step #5 gate are the
    // steps whose +0x78 list holds the graph header g+0x39D8. List them all, so the one
    // that started and never completed is named (hash +0xDC, body +0x50, flags +0xD8).
    {
        const uint64_t gate = g + 0x39D8;
        uint32_t carriers = 0;
        for (uint32_t i = 0; table && i < count && i < 1024; ++i) {
            uint64_t st = 0;
            if (!core::guarded_copy(&st, table + i * 8, 8) || !st)
                continue;
            uint8_t n = 0;
            core::guarded_copy(&n, st + 0x72, 1);
            if (n == 0 || n > 16)
                continue;
            uint64_t list[16]{};
            core::guarded_copy(list, st + 0x78, n * 8u);
            bool feeds = false;
            for (uint8_t k = 0; k < n; ++k)
                feeds |= list[k] == gate;
            if (!feeds)
                continue;
            ++carriers;
            uint32_t state = 0, hash = 0, flags = 0;
            uint64_t body = 0;
            uint16_t hdr = 0;
            uint8_t mode = 0, latch = 0;
            core::guarded_copy(&state, st + 0xF0, 4);
            core::guarded_copy(&hash, st + 0xDC, 4);
            core::guarded_copy(&flags, st + 0xD8, 4);
            core::guarded_copy(&body, st + 0x50, 8);
            core::guarded_copy(&hdr, st + 0x70, 2);
            core::guarded_copy(&mode, st + 0xE0, 1);
            core::guarded_copy(&latch, st + 0xF6, 1);
            const bool in = body >= base && body < base + 0x0B06'D000;
            PSP_INFO("steps %s: gate+39D8 producer #%u hash %08X body %s0x%llX flags %08X "
                     "(%s) mode %u state %u hdr %u latch %u list %u",
                     when, i, hash, in ? "g" : "",
                     static_cast<unsigned long long>(in ? body - base : body), flags,
                     (flags & 8) ? "sync" : "job", mode, state, hdr, latch, n);
        }
        uint16_t left = 0;
        core::guarded_copy(&left, g + 0x39E0, 2);
        PSP_INFO("steps %s: gate+39D8 has %u producers listed, %u arrival(s) still owed", when,
                 carriers, left);
    }
    PSP_INFO("steps %s: state histogram 0:%u 1:%u 2:%u 3:%u other:%u", when, hist[0], hist[1],
             hist[2], hist[3], hist[4]);
    uint64_t pump_graph = 0;
    core::guarded_copy(&pump_graph, base + 0x0AB7'60A0, 8);
    PSP_INFO("steps %s: pump callback graph *(0xAB760A0) = 0x%llX (%s main)", when,
             static_cast<unsigned long long>(pump_graph), pump_graph == g ? "is" : "is not");
    // The graph-job pool (05o): passed steps are submitted as jobs from here.
    uint64_t pool = 0;
    if (!core::guarded_copy(&pool, base + 0x0764'A8E8, sizeof pool) || !pool)
        return;
    uint64_t entries = 0;
    uint32_t stride = 0, cap = 0;
    core::guarded_copy(&entries, pool, 8);
    core::guarded_copy(&stride, pool + 8, 4);
    core::guarded_copy(&cap, pool + 0xC, 4);
    PSP_INFO("steps %s: graph-job pool 0x%llX entries 0x%llX stride %u cap %u", when,
             static_cast<unsigned long long>(pool), static_cast<unsigned long long>(entries),
             stride, cap);
    if (!entries || stride < 0x20 || stride > 0x4000 || cap == 0 || cap > 8192)
        return;
    for (uint32_t k = 0; k < 4 && k < cap; ++k) {
        uint32_t w[16]{};
        core::guarded_copy(w, entries + k * stride, sizeof w);
        PSP_INFO("steps %s: graph-job slot%u raw %08X %08X %08X %08X %08X %08X %08X %08X", when,
                 k, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
    }
    // Live slots: any slot whose tail refcount (same tail layout as the world-job pool,
    // stride - 4) is non-zero; the first words show what it runs.
    int shown = 0;
    for (uint32_t k = 0; k < cap && shown < 24; ++k) {
        uint32_t refs = 0;
        if (!core::guarded_copy(&refs, entries + k * stride + stride - 4, 4) || !refs)
            continue;
        uint64_t fn = 0, body = 0;
        core::guarded_copy(&fn, entries + k * stride, 8);
        core::guarded_copy(&body, entries + k * stride + 0xB0, 8);
        const auto rel = [&](uint64_t v) {
            return (v >= base && v < base + 0x0B06'D000) ? v - base : v;
        };
        PSP_INFO("steps %s: graph-job live slot %u refs %u fn 0x%llX body 0x%llX", when, k, refs,
                 static_cast<unsigned long long>(rel(fn)), static_cast<unsigned long long>(rel(body)));
        ++shown;
    }
    if (!shown)
        PSP_INFO("steps %s: graph-job pool has no live slot (tail refcount view)", when);
}


// --- camera steps during a released pass ---------------------------------------------
// The world graph holds camera steps that an external producer signals by index
// (sub_1402b5780(graph, index, 0)). Two camera producers pick their path from the pause
// state: with the hold latch (0xABBE2E0), the pause bits (0x7446278) and 0xABBE2E1 all
// clear - which is what a released pass looks like - 0x3E5E330 launches a camera
// sub-graph (*(0x9FEEFC8)+336) and signals the step only when that sub-graph completes,
// and 0x3E5EBE0 first runs a camera wait (sub_144d9d900). While paused they signal at
// once. Stall dumps (13:38) show 39 queued steps waiting on one parked mode-1 step, i.e.
// a signal that never came. During a released pass 0x3E5E330 takes the game's own paused
// path; 0x3E5EBE0 is counted to see whether its wait returns.
constexpr uint8_t kCamStepBytes[] = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x48, 0x80, 0x3D};
constexpr uint8_t kCamStep2Bytes[] = {0x56, 0x48, 0x83, 0xEC, 0x20, 0x80, 0x3D};
using CamStepFn = uint8_t(uint64_t);
using SignalStepFn = void(uint64_t, uint32_t, uint64_t);
CamStepFn* g_camstep_orig = nullptr;
CamStepFn* g_camstep2_orig = nullptr;
std::atomic<uint32_t> g_camstep_paused{0}, g_camstep_normal{0}, g_camstep2_in{0},
    g_camstep2_out{0};
// Off (observe only): 07c says the stranded busy-counter-4 item is completed by the frame
// context drain 0x4D9D900, which 0x3E5EBE0 runs only on its un-paused path.
constexpr bool kCameraStepsPausedPath = false;

uint8_t camstep_detour(uint64_t a1)
{
    // Observe-only experiment switch (off): folded behind `if constexpr` so its
    // constexpr-off && chain does not trip MSVC C4127 (/W4+/WX).
    if constexpr (kCameraStepsPausedPath) {
        if (g_release.load(std::memory_order_acquire)) {
            uint64_t graph = 0;
            uint32_t index = 0;
            if (core::guarded_copy(&graph, a1, 8) && core::guarded_copy(&index, a1 + 8, 4) &&
                graph) {
                g_camstep_paused.fetch_add(1, std::memory_order_relaxed);
                reinterpret_cast<SignalStepFn*>(core::image().base + 0x002B'5780)(graph, index, 0);
                return 1;
            }
        }
    }
    g_camstep_normal.fetch_add(1, std::memory_order_relaxed);
    return g_camstep_orig(a1);
}

uint8_t camstep2_detour(uint64_t a1)
{
    const bool rel = g_release.load(std::memory_order_acquire);
    if (rel)
        g_camstep2_in.fetch_add(1, std::memory_order_relaxed);
    const uint8_t r = g_camstep2_orig(a1);
    if (rel)
        g_camstep2_out.fetch_add(1, std::memory_order_relaxed);
    return r;
}

// The frame-context drain (07c: completes lane-4 busy items). Counted during released
// passes, with the context's ring state on entry.
constexpr uint8_t kDrainBytes[] = {0x56, 0x48, 0x83, 0xEC, 0x20, 0xC6, 0x41, 0x11, 0x01};
using DrainFn = void(uint64_t);
DrainFn* g_drain_orig = nullptr;
std::atomic<uint32_t> g_drain_calls{0}, g_drain_lines{0};

void drain_detour(uint64_t ctx)
{
    if (g_release.load(std::memory_order_acquire)) {
        g_drain_calls.fetch_add(1, std::memory_order_relaxed);
        if (g_drain_lines.fetch_add(1, std::memory_order_relaxed) < 12) {
            uint32_t head = 0, tail = 0;
            core::guarded_copy(&head, ctx + 0x2C, 4);
            core::guarded_copy(&tail, ctx + 0x30, 4);
            PSP_INFO("drain: released pass, ctx 0x%llX head %u tail %u tid %lu ret g0x%llX",
                     static_cast<unsigned long long>(ctx), head, tail, GetCurrentThreadId(),
                     static_cast<unsigned long long>(
                         reinterpret_cast<uintptr_t>(_ReturnAddress()) - core::image().base));
        }
    }
    g_drain_orig(ctx);
}

// --- busy-item registration (0x0074780) ---------------------------------------------
// Live run 2026-12-16 20:24: two worker threads registered the same busy item within one
// released pass (adds #293/#306, setup done both times); the counter went up twice and
// came down once, and the world's flush step waits on it forever. Registration sets the
// item's +0xC6 to 1 and its completion handler (0x48B4A80) swaps it back to 0, so +0xC6 == 1
// at entry means the item is still in flight. During a released pass, registrations into
// the busy-counter object are serialized and a second one for an item still in flight is
// not made (logged); normal play only counts how often that happens, so we learn whether
// the game ever does it outside our pass. No completion is faked: the first registration
// completes through the game's own handler.
constexpr bool kDedupeBusyItems = true;
constexpr uint8_t kRegisterBytes[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56,
                                      0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x40};
using RegisterFn = void(uint64_t, uint64_t, float, uint64_t);
RegisterFn* g_register_orig = nullptr;
std::mutex g_register_mx;
std::atomic<uint32_t> g_reg_normal_dupes{0}, g_reg_rel_dupes{0}, g_reg_rel_calls{0},
    g_reg_lines{0};

std::atomic<uint32_t> g_reuse_busy{0}, g_reuse_lines{0}, g_reuse_cbusy{0};
// 2026-12-16 22:06: two car parts share one node block (same item+0x98 owner); the second
// registered while the first's chain was still in flight, its re-initialization corrupted the
// pending words (flush node 0xFFFF) and its counter take was lost, leaving busy counter 4 up.
// During released passes a registration now waits for the block's previous counter take.
constexpr bool kWaitForBlock = true;
constexpr long long kBlockWaitMs = 50;
std::atomic<uint32_t> g_block_waits{0}, g_block_timeouts{0}, g_block_lines{0};
std::atomic<uint32_t> g_fn_norm_total{0}, g_fn_norm_pending{0}, g_fn_rel_total{0},
    g_fn_rel_pending{0}, g_fn_lines{0};

// Node-block reuse guard (released passes and the 20 s after them; see kWaitForBlock).
void reuse_guard(uint64_t item, uint64_t desc) noexcept
{
        // The node block 0x0074780 fills comes from 0x4E6F6F0: *(owner + idx*8 + 0x10) + 0x20
        // with owner = item+0x98 and idx = *(owner + 0xC0 + *(0x9FE5F68)). *(0x9FE5F68) is a
        // constant (13, set once at 0x48A4D83), so an item reuses one block for every
        // registration. If the last registration's completion (block+0x210, 0x48B4B20) has
        // not run yet, this one overwrites nodes that are still in flight.
        uint64_t owner = 0, blk = 0;
        uint8_t sel = 0, idx = 0;
        const uintptr_t b = core::image().base;
        if (core::guarded_copy(&owner, item + 0x98, 8) && owner &&
            core::guarded_copy(&sel, b + 0x09FE'5F68, 1) &&
            core::guarded_copy(&idx, owner + 0xC0 + sel, 1) &&
            core::guarded_copy(&blk, owner + idx * 8ull + 0x10, 8) && blk) {
            const uint64_t r14 = blk + 0x20;
            // The counter take (+0x1C8, 0x48B4A80) is built for every registration; the
            // completion at +0x210 only when desc+0x40/+0x62 ask for it (0x74C08), so the take
            // is the per-registration end marker.
            RunRec* rc = run_slot(r14 + 0x1C8, true);
            RunRec* regs = run_slot(r14 + 1, true);
            const uint32_t nreg = regs ? regs->n.fetch_add(1) : 0;
            // The completion C at +0x210 (0x48B4B20) links the frame-done node (desc+0x48,
            // the +3A50 gate) as its successor. 0x0074780 builds it when desc+0x40 != 0,
            // desc+0x62 == 1, item+0xD3 bit 0 and desc+0x50 != 1 (0x74B66..0x74C14). Count
            // the C nodes built per block so a reuse also waits for the previous C to run;
            // re-initialising a C still in flight leaves the +3A50 gate short by one.
            RunRec* cbuilt = run_slot(r14 + 2, true);
            RunRec* crun = run_slot(r14 + 0x210, true);
            uint8_t d62 = 0, d50 = 0, d3 = 0;
            uint64_t d40 = 0;
            core::guarded_copy(&d40, desc + 0x40, 8);
            core::guarded_copy(&d62, desc + 0x62, 1);
            core::guarded_copy(&d50, desc + 0x50, 1);
            core::guarded_copy(&d3, item + 0xD3, 1);
            const bool builds_c = d40 && d62 == 1 && (d3 & 1) && d50 != 1;
            const uint32_t nc_prev = cbuilt ? (builds_c ? cbuilt->n.fetch_add(1)
                                                        : cbuilt->n.load())
                                            : 0;
            const uint32_t ncomp = rc ? rc->n.load() : 0;
            const bool c_busy = crun && crun->n.load() < nc_prev;
            uint16_t p140 = 0, p1c8 = 0, p210 = 0;
            core::guarded_copy(&p140, r14 + 0x148, 2);
            core::guarded_copy(&p1c8, r14 + 0x1D0, 2);
            core::guarded_copy(&p210, r14 + 0x218, 2);
            if (nreg > ncomp && kWaitForBlock && rc) {
                // The fix: let the block's previous chain finish first. Its counter take runs
                // on a game worker by itself; this thread only waits for that, briefly, and
                // goes on regardless after kBlockWaitMs (logged) so it can never hang here.
                LARGE_INTEGER f, t0, t1;
                QueryPerformanceFrequency(&f);
                QueryPerformanceCounter(&t0);
                bool done = false;
                for (;;) {
                    if (rc->n.load(std::memory_order_acquire) >= nreg) {
                        done = true;
                        break;
                    }
                    QueryPerformanceCounter(&t1);
                    if ((t1.QuadPart - t0.QuadPart) * 1000 >= kBlockWaitMs * f.QuadPart)
                        break;
                    YieldProcessor();
                    SwitchToThread();
                }
                QueryPerformanceCounter(&t1);
                const long long us = (t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart;
                g_block_waits.fetch_add(1, std::memory_order_relaxed);
                if (!done)
                    g_block_timeouts.fetch_add(1, std::memory_order_relaxed);
                if (g_block_lines.fetch_add(1, std::memory_order_relaxed) < 12)
                    PSP_INFO("busy register: item 0x%llX waited %lld us for block 0x%llX's last "
                             "chain (%s)",
                             static_cast<unsigned long long>(item), us,
                             static_cast<unsigned long long>(r14),
                             done ? "it finished" : "TIMED OUT, registering anyway");
            }
            if (c_busy)
                g_reuse_cbusy.fetch_add(1, std::memory_order_relaxed);
            if (nreg > ncomp) {
                g_reuse_busy.fetch_add(1, std::memory_order_relaxed);
                if (g_reuse_lines.fetch_add(1, std::memory_order_relaxed) < 10)
                    PSP_WARN("busy register: item 0x%llX block 0x%llX reused while its last "
                             "chain is in flight (registrations %u, takes run %u; pending "
                             "+140 %u +1C8 %u +210 %u)",
                             static_cast<unsigned long long>(item),
                             static_cast<unsigned long long>(r14), nreg, ncomp, p140, p1c8, p210);
            }
        }
}

void register_detour(uint64_t obj, uint64_t item, float weight, uint64_t desc)
{
    uint64_t busy = 0;
    core::guarded_copy(&busy, core::image().base + 0x07C1'7A00, 8);
    if (!item || obj != busy) {
        g_register_orig(obj, item, weight, desc);
        return;
    }
    {
        // 07e/08: the completion also waits on desc+0x48, the frame context's frame-done node.
        // Is that node still pending (+8 low word) when work is registered against it, in
        // normal play and during a released pass?
        uint64_t node = 0;
        uint16_t pend = 0;
        core::guarded_copy(&node, desc + 0x48, 8);
        if (node)
            core::guarded_copy(&pend, node + 8, 2);
        const bool rel = g_release.load(std::memory_order_acquire);
        (rel ? g_fn_rel_total : g_fn_norm_total).fetch_add(1, std::memory_order_relaxed);
        if (pend)
            (rel ? g_fn_rel_pending : g_fn_norm_pending).fetch_add(1, std::memory_order_relaxed);
        if (g_fn_lines.fetch_add(1, std::memory_order_relaxed) < 6 || (rel && pend &&
                                                                     g_reg_lines.load() < 8))
            PSP_DEBUG("busy register: %s, frame-done node 0x%llX pending %u (item 0x%llX)",
                     rel ? "released pass" : "normal play",
                     static_cast<unsigned long long>(node), pend,
                     static_cast<unsigned long long>(item));
    }
    if (!g_release.load(std::memory_order_acquire)) {
        uint8_t c6 = 0;
        core::guarded_copy(&c6, item + 0xC6, 1);
        if (c6 == 1 && g_reg_normal_dupes.fetch_add(1, std::memory_order_relaxed) < 4)
            PSP_DEBUG("busy register: normal play, item 0x%llX registered while in flight (ret "
                     "g0x%llX)",
                     static_cast<unsigned long long>(item),
                     static_cast<unsigned long long>(
                         reinterpret_cast<uintptr_t>(_ReturnAddress()) - core::image().base));
        if (in_post_window())
            reuse_guard(item, desc);
        g_register_orig(obj, item, weight, desc);
        return;
    }
    g_reg_rel_calls.fetch_add(1, std::memory_order_relaxed);
    reuse_guard(item, desc);
    std::lock_guard<std::mutex> lk(g_register_mx);
    uint8_t c6 = 0;
    core::guarded_copy(&c6, item + 0xC6, 1);
    if (kDedupeBusyItems && c6 == 1) {
        g_reg_rel_dupes.fetch_add(1, std::memory_order_relaxed);
        if (g_reg_lines.fetch_add(1, std::memory_order_relaxed) < 12)
            PSP_DEBUG("busy register: released pass, item 0x%llX still in flight; second "
                     "registration not made (tid %lu ret g0x%llX)",
                     static_cast<unsigned long long>(item), GetCurrentThreadId(),
                     static_cast<unsigned long long>(
                         reinterpret_cast<uintptr_t>(_ReturnAddress()) - core::image().base));
        return;
    }
    g_register_orig(obj, item, weight, desc);
}

void camstep_print(const char* when) noexcept
{
    PSP_INFO("drain %s: %u calls during released passes", when, g_drain_calls.load());
    PSP_INFO("busy register %s: released calls %u, duplicates not made %u; normal-play "
             "duplicates %u",
             when, g_reg_rel_calls.load(), g_reg_rel_dupes.load(), g_reg_normal_dupes.load());
    PSP_INFO("busy register %s: blocks reused while their last chain was in flight: %u (waited "
             "%u, timed out %u); reused while the last completion C had not run: %u",
             when, g_reuse_busy.load(), g_block_waits.load(), g_block_timeouts.load(),
             g_reuse_cbusy.load());
    PSP_INFO("busy register %s: frame-done node still pending at registration: normal %u of "
             "%u, released %u of %u",
             when, g_fn_norm_pending.load(), g_fn_norm_total.load(), g_fn_rel_pending.load(),
             g_fn_rel_total.load());
    PSP_INFO("camera steps %s: sub-graph producer paused path %u, normal %u; camera wait "
             "entered %u, returned %u",
             when, g_camstep_paused.load(), g_camstep_normal.load(), g_camstep2_in.load(),
             g_camstep2_out.load());
}

// Who signals main-graph steps by index (sub_1402b5780(graph, index, ctx))? The parked
// step at the stall (#5 in the +0x40 array, mode 1, occurrence 1) waits for one of these.
// Logs callers for the main graph: the first 80 in normal play (who signals #5 when the
// world runs paused-free), and the first 80 during each released pass.
constexpr uint8_t kSignalBytes[] = {0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0xC8, 0x0A,
                                    0x00, 0x00};
using SignalFn = void(uint64_t, uint32_t, uint64_t);
SignalFn* g_signal_orig = nullptr;
std::atomic<uint32_t> g_sig_normal_lines{0}, g_sig_rel_lines{0};

void signal_detour(uint64_t graph, uint32_t index, uint64_t ctx)
{
    const uintptr_t base = core::image().base;
    uint64_t main = 0;
    core::guarded_copy(&main, base + 0x093F'35D8, sizeof main);
    if (graph == main) {
        const bool rel = g_release.load(std::memory_order_acquire);
        auto& lines = rel ? g_sig_rel_lines : g_sig_normal_lines;
        // Normal play: only the step that parks at the stall (index 5 in both dumps).
        if ((rel || index == 5) && lines.fetch_add(1, std::memory_order_relaxed) < 80) {
            const uint64_t ra = reinterpret_cast<uint64_t>(_ReturnAddress());
            const bool g = ra >= base && ra < base + 0x0B06'D000;
            PSP_INFO("signal %s: main step #%u from %s0x%llX tid %lu", rel ? "released" : "normal",
                     index, g ? "g" : "", static_cast<unsigned long long>(g ? ra - base : ra),
                     static_cast<unsigned long>(GetCurrentThreadId()));
        }
    }
    g_signal_orig(graph, index, ctx);
}

// Step #5's producer (13:52): sub_142096e10 does lock dec graph+0x39E0 and signals the
// step stored at +0x38D8 when it reaches zero (a counted barrier, re-armed per frame; the
// direct variant 0x20975D0 hangs in a barrier slot at +0x39D8). In the stuck launch it
// never fired. Log who calls it (stack) in normal play and during a release, and the
// barrier count.
constexpr uint8_t kBarrierBytes[] = {0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x0D};
using BarrierFn = uint8_t();
BarrierFn* g_barrier_orig = nullptr;
std::atomic<uint32_t> g_bar_normal{0}, g_bar_rel{0};

uint8_t barrier_detour()
{
    const bool rel = g_release.load(std::memory_order_acquire);
    auto& lines = rel ? g_bar_rel : g_bar_normal;
    if (lines.fetch_add(1, std::memory_order_relaxed) < 24) {
        const uintptr_t base = core::image().base;
        void* fr[10]{};
        const USHORT n = RtlCaptureStackBackTrace(1, 10, fr, nullptr);
        char buf[200];
        int at = 0;
        for (USHORT i = 0; i < n && at < 180; ++i) {
            const uint64_t a = reinterpret_cast<uint64_t>(fr[i]);
            if (a >= base && a < base + 0x0B06'D000)
                at += std::snprintf(buf + at, sizeof buf - at, " g%llX",
                                    static_cast<unsigned long long>(a - base));
        }
        buf[at] = 0;
        uint64_t g = 0;
        uint16_t cnt = 0;
        core::guarded_copy(&g, base + 0x093F'35D8, 8);
        core::guarded_copy(&cnt, g + 0x39E0, 2);
        PSP_INFO("barrier 38D8 %s: count %u tid %lu stack%s", rel ? "released" : "normal", cnt,
                 static_cast<unsigned long>(GetCurrentThreadId()), buf);
    }
    return g_barrier_orig();
}

// --- in-car stall: release a stalled step barrier (05p) ------------------------------
// The main graph gates three steps behind counted barriers (slots built in 0x9DE520 at
// graph+0x3968/+0x39D8/+0x3A48: fn, u16 count, tag 0x1005). Each frame a frame-context job
// (0x2097690 begins *(0x9975A40) with slot +0x39D8 as its completion target) feeds the
// +0x39D8 barrier; in a car during a released pass one arrival never comes (live: armed
// 56, 55 arrivals, stall at 1), so step [graph+0x38D8] stays parked, 39 steps wait behind
// it and the update thread waits on the batch forever. The game completes the same gate
// without a count through the slot's own fn (0x20975B0/D0/F0 -> WorldSys_ReleaseStep
// 0x2B5780, idempotent via the step's +0xF6 latch). At a stall (no world pass for
// kRescueAfterMs during a released pass, batch waiting, the gate step parked, its barrier
// short) this calls that fn once for the stuck gate. It runs on the game's screenshot
// worker (called from the capture loop), never on a thread of ours. Untested in game.
constexpr bool kBarrierRelease = true;
constexpr ULONGLONG kRescueAgainMs = 60;
constexpr ULONGLONG kRescueAfterMs = 1500; // after the 1 s stall dump, so the dump sees the stuck state
constexpr uint8_t kSlotFnBytes[3][20] = {
    // 0x20975B0: sub rsp,28; mov rcx,[g]; xor r8d,r8d; mov edx,[rcx+38D4]
    {0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x0D, 0x1D, 0xC0, 0x35, 0x07, 0x45, 0x31, 0xC0, 0x8B,
     0x91, 0xD4, 0x38, 0x00, 0x00},
    // 0x20975D0: ... mov edx,[rcx+38D8]
    {0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x0D, 0xFD, 0xBF, 0x35, 0x07, 0x45, 0x31, 0xC0, 0x8B,
     0x91, 0xD8, 0x38, 0x00, 0x00},
    // 0x20975F0: ... mov edx,[rcx+38DC]
    {0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x0D, 0xDD, 0xBF, 0x35, 0x07, 0x45, 0x31, 0xC0, 0x8B,
     0x91, 0xDC, 0x38, 0x00, 0x00},
};
struct BarrierGate {
    uint32_t count_off; // u16 barrier count
    uint32_t index_off; // step index the gate releases
    uint32_t fn_rva;    // the slot's own completion fn
};
// Trap (pass 11): 0x04F4B6F0 is NOT a barrier arm. It is Slot40Record_Reset, a 63-byte
// renderer-record leaf that initialises one 0x40-byte record inside a 40-record array;
// calling it as a barrier release corrupts that array. The real pair is
// BarrierSlots_Arm4 0x009DE520 + Barrier_Arrive 0x02096E10 (lock dec [graph+0x39E0]; at
// old == 1 release the gate step). The three fns below are the slots' own completion fns
// and are byte-gated at the call site.
constexpr BarrierGate kGates[3] = {
    {0x3970, 0x38D4, 0x0209'75B0},
    {0x39E0, 0x38D8, 0x0209'75D0},
    {0x3A50, 0x38DC, 0x0209'75F0},
};
std::atomic<uint32_t> g_rescue_pass{0xFFFFFFFF};
std::atomic<uint32_t> g_rescues{0};
} // namespace

// --- fault log around the shot ----------------------------------------------------------
// 2026-12-16 22:09: the first in-car exposure with the block wait ran all 42 passes, then the
// game closed with no dump and no event-log entry, before the photo was written. During a
// released pass and for 20 s after it, log the first faults the process raises (first
// chance; the game may still handle them): code, where (game rva or our module), thread, and
// the top stack qwords that point into the game.
std::atomic<uint32_t> g_fault_lines{0};
PVOID g_fault_veh = nullptr;

LONG CALLBACK fault_handler(EXCEPTION_POINTERS* ep)
{
    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code != EXCEPTION_ACCESS_VIOLATION && code != EXCEPTION_ILLEGAL_INSTRUCTION &&
        code != EXCEPTION_INT_DIVIDE_BY_ZERO && code != EXCEPTION_STACK_OVERFLOW &&
        code != EXCEPTION_BREAKPOINT && code != 0xC0000409 && code != 0xC0000374 &&
        code != EXCEPTION_PRIV_INSTRUCTION && code != EXCEPTION_IN_PAGE_ERROR)
        return EXCEPTION_CONTINUE_SEARCH;
    const bool rel = g_release.load(std::memory_order_relaxed);
    const ULONGLONG end = g_rel_end_ms.load(std::memory_order_relaxed);
    if (!rel && !(end && GetTickCount64() - end < 20000))
        return EXCEPTION_CONTINUE_SEARCH;
    const uintptr_t b = core::image().base, sz = core::image().size;
    const uintptr_t ip = reinterpret_cast<uintptr_t>(ep->ExceptionRecord->ExceptionAddress);
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&fault_handler), &self);
    HMODULE at = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(ip), &at);
    // Our own guarded reads fault on purpose; skip faults inside our module.
    if (at && at == self && code == EXCEPTION_ACCESS_VIOLATION)
        return EXCEPTION_CONTINUE_SEARCH;
    if (g_fault_lines.fetch_add(1, std::memory_order_relaxed) >= 8)
        return EXCEPTION_CONTINUE_SEARCH;
    char where[96];
    if (ip >= b && ip < b + sz)
        snprintf(where, sizeof where, "game+0x%llX", static_cast<unsigned long long>(ip - b));
    else if (at) {
        wchar_t name[MAX_PATH] = {};
        GetModuleFileNameW(at, name, MAX_PATH);
        const wchar_t* leaf = wcsrchr(name, L'\\');
        snprintf(where, sizeof where, "%ls+0x%llX", leaf ? leaf + 1 : name,
                 static_cast<unsigned long long>(ip - reinterpret_cast<uintptr_t>(at)));
    } else
        snprintf(where, sizeof where, "0x%llX", static_cast<unsigned long long>(ip));
    const auto* er = ep->ExceptionRecord;
    PSP_WARN("fault %s: code %08lX at %s, tid %lu, info %llX %llX, %ld ms after the release "
             "ended",
             rel ? "during a released pass" : "after the shot", code, where,
             GetCurrentThreadId(),
             static_cast<unsigned long long>(er->NumberParameters > 0 ? er->ExceptionInformation[0] : 0),
             static_cast<unsigned long long>(er->NumberParameters > 1 ? er->ExceptionInformation[1] : 0),
             rel ? -1L : static_cast<long>(GetTickCount64() - end));
    const auto* c = ep->ContextRecord;
    PSP_WARN("fault: rax %llX rbx %llX rcx %llX rdx %llX rsi %llX rdi %llX r8 %llX r14 %llX",
             c->Rax, c->Rbx, c->Rcx, c->Rdx, c->Rsi, c->Rdi, c->R8, c->R14);
    char stk[256];
    int n = 0, k = 0;
    for (int i = 0; i < 64 && k < 8; ++i) {
        uint64_t v = 0;
        if (!core::guarded_copy(&v, c->Rsp + i * 8ull, 8))
            break;
        if (v >= b && v < b + sz) {
            n += snprintf(stk + n, sizeof stk - n, " g%llX", static_cast<unsigned long long>(v - b));
            ++k;
        }
    }
    stk[n] = 0;
    PSP_WARN("fault: stack%s", stk);
    return EXCEPTION_CONTINUE_SEARCH;
}

namespace {
// --- secondary motion (hair / ped cloth) step time (10a) ----------------------------------
// The whole hair/cloth chain reads no clock: its step time is one float, copied by the
// component pre-step (class_146678bd0::vf2 0x48B63F0) from its caller's step context
// [ctx+0xC] into this+0x50 (0x48B640F, the only writer), and handed to the job by vf5.
// During a long exposure that context may not carry the world's step (hair whips and flips
// while the body moves one slice per frame). While released passes run, the field is set to
// what the main game clock advanced this pass (= the body's step), only when the two
// differ. `hair_dt` under [photo]: 1 = on (default), 0 = log only.
constexpr uint8_t kSecMotionBytes[] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0xF6,
                                       0x41, 0x54, 0x01, 0x48, 0x8B, 0x79, 0x40, 0x48};
using SecMotionFn = uint64_t(uint64_t, uint64_t, uint64_t, uint64_t);
SecMotionFn* g_secmotion_orig = nullptr;
std::atomic<int> g_hair_mode{1};
std::atomic<uint32_t> g_hair_calls{0}, g_hair_fixed{0}, g_hair_lines{0};
std::atomic<float> g_hair_ctx_min{0.0f}, g_hair_ctx_max{0.0f};
constexpr uint32_t kHairLines = 48;
// Clock dt fields (+0x0C of each clock block, 03 §1.1 / 09a q5): unscaled sim, fixed-step
// (published even while held), render. Read only for the log.
constexpr uint32_t kUnscaledDtRva = 0x0A94'3774;
constexpr uint32_t kFixedDtRva = 0x0A95'8364;
constexpr uint32_t kRenderDtRva = 0x0A94'3794;

float read_f32(uintptr_t addr) noexcept
{
    float v = 0.0f;
    if (!addr || !core::guarded_copy(&v, addr, sizeof v))
        return 0.0f;
    return v;
}

void atomic_min_max(float v) noexcept
{
    float lo = g_hair_ctx_min.load(std::memory_order_relaxed);
    while ((lo == 0.0f || v < lo) && !g_hair_ctx_min.compare_exchange_weak(lo, v)) {
    }
    float hi = g_hair_ctx_max.load(std::memory_order_relaxed);
    while (v > hi && !g_hair_ctx_max.compare_exchange_weak(hi, v)) {
    }
}

// --- freeze the player's hair / clothes during an exposure (10c §2) ----------------------
// A secondary-motion component's owner is *(comp+0x38) (stored by the base ctor at
// 0x4FF26C9). Whether an owner belongs to the player is decided once per owner: the owner is
// the player's person object, or holds a pointer to it or its entity id (+0x9C) in its 168
// bytes. The player's components then get no step at all during released passes (no job is
// submitted, the strands keep the shutter pose). `freeze_player_hair` under [photo].
// freeze_all_hair (default 1): skip EVERY secondary-motion step during the shot window,
// not just owner-matched ones. The 2026-12-20 field log proved the owner heuristic below
// matched 0 of 64+ components ("other (no link)" on every verdict) and a missed component
// then whipped through 25..90 ms caller steps per pass against an 8.3 ms world slice.
std::atomic<int> g_freeze_all{1};
std::atomic<int> g_freeze_hair{1};
std::atomic<uint32_t> g_frozen_steps{0};
struct OwnerVerdict {
    uint64_t owner;
    bool player;
};
std::mutex g_owner_mutex;
OwnerVerdict g_owner_cache[128];
uint32_t g_owner_count = 0;
uintptr_t g_owner_ped = 0; // the person object the cache was built for

bool owner_is_player(uint64_t owner, uint64_t self) noexcept
{
    const uintptr_t ped = follow_player_ped();
    if (!ped || !owner)
        return false;
    std::lock_guard lock(g_owner_mutex);
    if (g_owner_ped != ped) {
        g_owner_ped = ped;
        g_owner_count = 0;
    }
    for (uint32_t i = 0; i < g_owner_count; ++i)
        if (g_owner_cache[i].owner == owner)
            return g_owner_cache[i].player;
    uint32_t ped_id = 0;
    core::guarded_copy(&ped_id, ped + 0x9C, sizeof ped_id);
    bool player = owner == ped;
    int how = player ? 1 : 0;
    uint8_t bytes[0xA8] = {};
    if (!player && core::guarded_copy(bytes, owner, sizeof bytes)) {
        for (size_t off = 0; off + 8 <= sizeof bytes && !player; off += 8) {
            uint64_t q = 0;
            std::memcpy(&q, bytes + off, 8);
            if (q == ped) {
                player = true;
                how = 2;
            }
        }
        for (size_t off = 0; off + 4 <= sizeof bytes && !player && ped_id; off += 4) {
            uint32_t d = 0;
            std::memcpy(&d, bytes + off, 4);
            if (d == ped_id) {
                player = true;
                how = 3;
            }
        }
    }
    if (g_owner_count < 128)
        g_owner_cache[g_owner_count++] = OwnerVerdict{owner, player};
    static std::atomic<uint32_t> s_lines{0};
    if (s_lines.fetch_add(1, std::memory_order_relaxed) < 64) {
        uint64_t node = 0, container = 0;
        core::guarded_copy(&node, self + 0x28, 8);
        if (node)
            core::guarded_copy(&container, node, 8);
        PSP_INFO("freeze: comp %llx owner %llx container %llx -> %s (%s; ped %llx id %08X)",
                 static_cast<unsigned long long>(self), static_cast<unsigned long long>(owner),
                 static_cast<unsigned long long>(container), player ? "PLAYER" : "other",
                 how == 1 ? "owner is ped" : how == 2 ? "ped pointer in owner" :
                 how == 3 ? "ped id in owner" : "no link",
                 static_cast<unsigned long long>(ped), ped_id);
    }
    return player;
}

// In a moving vehicle the frozen strands stay where they were in the world while the car
// carries the head away, so there the hair is stepped instead, at exactly the world's step.
// The step has to go in BEFORE the pre-step runs: vf2 copies [ctx+0xC] into this+0x50 and
// submits the job itself (0x4FDED40 behind its dt>0 gate), so the old after-the-call
// overwrite of +0x50 came too late and LOD-skipped callers still handed 25..90 ms steps
// to an 8 ms world. `vehicle_hair` under [photo]: 1 (default) = step at the world step in
// a vehicle, 0 = freeze as on foot.
std::atomic<int> g_vehicle_hair{1};
std::atomic<uint32_t> g_vehicle_steps{0}, g_vehicle_ctx_fixed{0};

uint64_t secmotion_detour(uint64_t self, uint64_t ctx, uint64_t a3, uint64_t a4)
{
    if (g_vehicle_hair.load(std::memory_order_relaxed) && follow_in_vehicle() &&
        g_release.load(std::memory_order_acquire) &&
        g_slice.load(std::memory_order_relaxed) > 0.0f && self && ctx) {
        const Resolved& r = resolved();
        const float world_dt = read_f32(r.main_clock ? r.main_clock + 0x0C : 0);
        const float ctx_dt = read_f32(ctx + 0x0C);
        if (world_dt > 0.0f && ctx_dt > 0.0f) {
            if (std::fabs(ctx_dt - world_dt) > world_dt * 0.02f) {
                // Idempotent for every component sharing this context during the pass:
                // all of them get the same world step.
                core::guarded_store(ctx + 0x0C, &world_dt, sizeof world_dt);
                g_vehicle_ctx_fixed.fetch_add(1, std::memory_order_relaxed);
            }
            g_vehicle_steps.fetch_add(1, std::memory_order_relaxed);
        }
        return g_secmotion_orig(self, ctx, a3, a4);
    }
    // Freeze-all (freeze_all_hair, default 1): no secondary-motion step runs during a
    // released window. The 2026-12-20 field log proved the owner heuristic below matches
    // nothing (64+ components, all "no link") and every missed component then got the
    // caller's wall-clock step (25..90 ms observed) once per pass: 6082 whipped steps in
    // one 0.5 s exposure. Skipping the pre-step outright is deterministic, and the resume
    // is seamless because the step field keeps its pre-shot value (no step is submitted,
    // nothing is written).
    if (g_freeze_all.load(std::memory_order_relaxed) &&
        g_release.load(std::memory_order_acquire) &&
        g_slice.load(std::memory_order_relaxed) > 0.0f && self) {
        g_frozen_steps.fetch_add(1, std::memory_order_relaxed);
        return 1;
    }
    if (g_freeze_hair.load(std::memory_order_relaxed) && g_release.load(std::memory_order_acquire) &&
        g_slice.load(std::memory_order_relaxed) > 0.0f && self) {
        uint64_t owner = 0;
        if (core::guarded_copy(&owner, self + 0x38, 8) && owner_is_player(owner, self)) {
            g_frozen_steps.fetch_add(1, std::memory_order_relaxed);
            return 1;
        }
    }
    const uint64_t result = g_secmotion_orig(self, ctx, a3, a4);
    if (!g_release.load(std::memory_order_acquire) || !self || !ctx)
        return result;
    const float ctx_dt = read_f32(ctx + 0x0C);
    if (!(ctx_dt > 0.0f))
        return result; // vf2 submitted no step (0x48B6422)
    const Resolved& r = resolved();
    const float main_dt = read_f32(r.main_clock ? r.main_clock + 0x0C : 0);
    g_hair_calls.fetch_add(1, std::memory_order_relaxed);
    atomic_min_max(ctx_dt);
    const bool differs = main_dt > 0.0f && std::fabs(ctx_dt - main_dt) > main_dt * 0.02f;
    const bool fix = differs && g_hair_mode.load(std::memory_order_relaxed) == 1;
    static std::atomic<uint32_t> s_plain{0};
    if (g_hair_calls.load(std::memory_order_relaxed) == 1)
        s_plain.store(0, std::memory_order_relaxed);
    const bool want_line = differs || s_plain.fetch_add(1, std::memory_order_relaxed) < 4;
    if (want_line && g_hair_lines.fetch_add(1, std::memory_order_relaxed) < kHairLines) {
        const uintptr_t base = core::image().base;
        PSP_INFO("hair: pass %u comp %llx ctx dt %.6f main %.6f unscaled %.6f fixed %.6f "
                 "render %.6f%s",
                 g_released_passes.load(std::memory_order_relaxed),
                 static_cast<unsigned long long>(self), ctx_dt, main_dt,
                 read_f32(base + kUnscaledDtRva), read_f32(base + kFixedDtRva),
                 read_f32(base + kRenderDtRva), fix ? " -> set to main" : "");
    }
    if (fix) {
        core::guarded_store(self + 0x50, &main_dt, sizeof main_dt);
        g_hair_fixed.fetch_add(1, std::memory_order_relaxed);
    }
    return result;
}

void hair_reset() noexcept
{
    g_hair_calls.store(0, std::memory_order_relaxed);
    g_hair_fixed.store(0, std::memory_order_relaxed);
    g_hair_lines.store(0, std::memory_order_relaxed);
    g_hair_ctx_min.store(0.0f, std::memory_order_relaxed);
    g_hair_ctx_max.store(0.0f, std::memory_order_relaxed);
    uint8_t regime = 0;
    const float floor = frame_floor(&regime);
    PSP_INFO("time: frame clamp %s, regime %c, floor %.6f s (A %.6f, B %.6f), hair_dt %d",
             frame_clamp().ok ? "found" : "NOT found (raw formula)", regime ? 'B' : 'A', floor,
             read_f32(frame_clamp().floor_a), read_f32(frame_clamp().floor_b),
             g_hair_mode.load(std::memory_order_relaxed));
}

void hair_summary() noexcept
{
    PSP_INFO("hair: %u steps, %u set to the world step, context dt %.6f..%.6f s",
             g_hair_calls.load(std::memory_order_relaxed),
             g_hair_fixed.load(std::memory_order_relaxed),
             g_hair_ctx_min.load(std::memory_order_relaxed),
             g_hair_ctx_max.load(std::memory_order_relaxed));
}
} // namespace

namespace {
// --- exact world steps (09a q5 §2/§7.2) --------------------------------------------------
// The scale route makes each pass advance clamp(raw now) x slice / clamp(raw last frame):
// capture frames vary, so passes ranged 0.33..80 ms for an 8 ms slice (Dec 20 log), and hair
// kicked forward on every uneven step. GameTimeChannel_Advance(clock, raw dt, scale, clamp)
// with clamp 0 advances by exactly raw x scale, so during engine-timed passes the gameplay
// clock and the second scaled clock get (slice, 1.0, 0): every pass is exactly one slice.
// The first passes ramp from the last running frame time down to the slice, so the change
// of step is gradual (it falls in the settle run). Real-time clocks are left alone (10a).
constexpr uint8_t kAdvanceBytes[] = {0x45, 0x84, 0xC9, 0x74, 0x51};
using AdvanceFn = uint64_t(uint64_t clock, float dt_raw, float scale, uint8_t clamp);
AdvanceFn* g_advance_orig = nullptr;
constexpr uint32_t kGameplayClockRva = 0x0ABB'EF40;
constexpr uint32_t kScaled2ClockRva = 0x0856'C6B4;
constexpr uint32_t kRampPasses = 12;
std::atomic<float> g_ramp_from{0.0f};
std::atomic<uint32_t> g_exact_steps{0};

uint64_t advance_detour(uint64_t clock, float dt_raw, float scale, uint8_t clamp)
{
    if (g_release.load(std::memory_order_acquire)) {
        const float slice = g_slice.load(std::memory_order_relaxed);
        const uintptr_t base = core::image().base;
        if (slice > 0.0f && (clock == base + kGameplayClockRva || clock == base + kScaled2ClockRva)) {
            float step = slice;
            const uint32_t pass = g_released_passes.load(std::memory_order_relaxed);
            const float from = g_ramp_from.load(std::memory_order_relaxed);
            if (pass < kRampPasses && from > slice) {
                const float t = static_cast<float>(pass + 1) / static_cast<float>(kRampPasses + 1);
                step = from * std::pow(slice / from, t);
            }
            if (clock == base + kGameplayClockRva)
                g_exact_steps.fetch_add(1, std::memory_order_relaxed);
            return g_advance_orig(clock, step, 1.0f, 0);
        }
    }
    return g_advance_orig(clock, dt_raw, scale, clamp);
}
} // namespace

namespace {
// --- hold the player's car controls during an exposure (10c §4) --------------------------
// Every vehicle control write funnels through 0x5299CA0(ctrl, property key, &value8, flags,
// flags). Photo mode takes the pad, so during a long exposure the car's throttle, brake,
// steering, handbrake and yaw fall to zero and it coasts (the driver leans, hair flies
// forward). The last values written before photo mode opened are kept, and during engine-
// timed passes every write of those five to the player's car gets the kept value.
// `hold_vehicle_controls` under [photo].
constexpr uint8_t kPropSetBytes[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                                     0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0xA8};
using PropSetFn = uint64_t(uint64_t ctrl, uint64_t key, void* value, uint32_t a4, uint32_t a5);
PropSetFn* g_propset_orig = nullptr;
constexpr uint64_t kControlKeys[5] = {0xEA0151DC00000000ull, 0x0E83633C00000000ull,
                                      0x74D5E09100000000ull, 0x281E61A500000000ull,
                                      0xFDFFBE3000000000ull};
constexpr const char* kControlNames[5] = {"throttle", "brake", "steering", "handbrake", "yaw"};
std::atomic<int> g_hold_controls{1};
std::atomic<uint64_t> g_ctrl_value[5]{};
std::atomic<bool> g_ctrl_have[5]{};
std::atomic<uint64_t> g_ctrl_obj{0};
std::atomic<uint32_t> g_ctrl_held{0};

int control_index(uint64_t key) noexcept
{
    for (int i = 0; i < 5; ++i)
        if (kControlKeys[i] == key)
            return i;
    return -1;
}

uint64_t propset_detour(uint64_t ctrl, uint64_t key, void* value, uint32_t a4, uint32_t a5)
{
    const uintptr_t mine = follow_vehicle_ctrl();
    if (mine && ctrl == mine && value) {
        const int i = control_index(key);
        if (i >= 0) {
            if (g_release.load(std::memory_order_acquire)) {
                if (g_hold_controls.load(std::memory_order_relaxed) &&
                    g_slice.load(std::memory_order_relaxed) > 0.0f &&
                    g_ctrl_have[i].load(std::memory_order_relaxed) &&
                    g_ctrl_obj.load(std::memory_order_relaxed) == ctrl) {
                    uint64_t held = g_ctrl_value[i].load(std::memory_order_relaxed);
                    g_ctrl_held.fetch_add(1, std::memory_order_relaxed);
                    return g_propset_orig(ctrl, key, &held, a4, a5);
                }
            } else if (!photo_camera_live()) {
                uint64_t v = 0;
                if (core::guarded_copy(&v, reinterpret_cast<uintptr_t>(value), sizeof v)) {
                    if (g_ctrl_obj.exchange(ctrl, std::memory_order_relaxed) != ctrl)
                        for (auto& h : g_ctrl_have)
                            h.store(false, std::memory_order_relaxed);
                    g_ctrl_value[i].store(v, std::memory_order_relaxed);
                    g_ctrl_have[i].store(true, std::memory_order_relaxed);
                }
            }
        }
    }
    return g_propset_orig(ctrl, key, value, a4, a5);
}

void controls_report(const char* when) noexcept
{
    char line[512];
    int n = std::snprintf(line, sizeof line, "controls %s: obj %llx", when,
                          static_cast<unsigned long long>(g_ctrl_obj.load()));
    for (int i = 0; i < 5 && n > 0 && n < static_cast<int>(sizeof line); ++i) {
        const uint64_t v = g_ctrl_value[i].load(std::memory_order_relaxed);
        float lo = 0.0f, hi = 0.0f;
        std::memcpy(&lo, &v, 4);
        std::memcpy(&hi, reinterpret_cast<const char*>(&v) + 4, 4);
        n += std::snprintf(line + n, sizeof line - n, ", %s %s%016llx (%.3f|%.3f)", kControlNames[i],
                           g_ctrl_have[i].load() ? "" : "none ", static_cast<unsigned long long>(v),
                           lo, hi);
    }
    PSP_INFO("%s", line);
}
} // namespace

namespace {
// --- pose freeze: TASK_SET_ANIM_RATE 0x04C03F00 ------------------------------------------
// Body read from the pinned exe: mov ebp,ecx (arg 1: entity id), mov esi,edx (arg 2: the
// rate slot id), mov ebx,r9d (arg 4), vmovaps xmm6,xmm2 -> the rate is the third
// FLOAT-class argument. It resolves (thread ctx, id), then for object type 0xFB writes the
// rate verbatim into the id-matched 12-byte records' f32 at +0x4C (no clamp: 0.0 freezes
// the slot) and for type 0x2a tail-calls 0x19BBD00(obj, slot, -, flags, rate). The body
// reads no stack arguments, so passing neutral zeros everywhere except id and rate covers
// the whole observed register set. Called only from the time-module detour (a game update
// thread, the TLS context the resolver wants), SEH-guarded: a fault disables the feature
// instead of taking the game down. Byte-gated at the prologue.
constexpr uint32_t kSetAnimRateRva = 0x04C0'3F00;
constexpr uint8_t kSetAnimRateBytes[] = {0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48,
                                         0x83, 0xEC, 0x40, 0xC5, 0xF8, 0x29, 0x74};

void pose_service() noexcept
{
    const int req = g_pose_req.exchange(-1, std::memory_order_acq_rel);
    if (req < 0 || !g_set_anim_rate)
        return;
    const uintptr_t ped = follow_player_ped();
    uint32_t id = 0;
    if (!ped || !core::guarded_copy(&id, ped + 0x9C, sizeof id) || !id) {
        // The ped id may not be resolved yet (release start) or may be gone (photo close);
        // retry a bounded number of updates so a restore can never be lost silently.
        if (g_pose_retries.fetch_add(1, std::memory_order_relaxed) < 32) {
            g_pose_req.store(req, std::memory_order_release);
        } else {
            PSP_WARN("pose: no ped id; anim rate %s not sent", req == 0 ? "freeze" : "RESTORE");
        }
        return;
    }
    const float rate = req == 0 ? 0.0f : 1.0f;
    // The slot is the record id at +0x44 and the live ids are not mapped yet, so every
    // plausible one is written: an unmatched slot is a no-op on the game side.
    // The record key at rec+0 is data-driven (the sibling network caller passes key
    // PAIRS from its own 12-byte records), so a narrow index sweep 0..15 is used: the
    // 0xFB path is a strict no-op on unmatched keys, while the 0x2a path defers to a
    // checker that may allocate - hence narrow, not exhaustive. The log line makes a
    // miss visible instead of silent; if the pose still drifts, widen via probe D1-p1
    // (log the resolved record table) or switch to a store-site detour.
    uint32_t n = 0;
    __try {
        for (uint32_t slot = 0; slot < 16; ++slot) {
            g_set_anim_rate(id, slot, 0, 0, 0.0f, 0.0f, rate);
            ++n;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        PSP_WARN("pose: TASK_SET_ANIM_RATE faulted; pose freeze is off");
        g_set_anim_rate = nullptr;
        return;
    }
    g_pose_calls.fetch_add(n, std::memory_order_relaxed);
    g_pose_retries.store(0, std::memory_order_relaxed);
    g_pose_frozen_id.store(req == 0 ? id : 0, std::memory_order_release);
    PSP_INFO("pose: anim rate %s for ped id %08X (%u slot call(s))",
             req == 0 ? "frozen at 0.0" : "restored to 1.0", id, n);
}
} // namespace

void timeflow_set_vehicle_hair(int on) noexcept
{
    g_vehicle_hair.store(on, std::memory_order_relaxed);
}

void timeflow_set_freeze_all(int on) noexcept
{
    g_freeze_all.store(on, std::memory_order_relaxed);
}

void timeflow_set_pose_freeze(int on) noexcept
{
    g_pose_on.store(on, std::memory_order_relaxed);
}

void timeflow_set_freeze(int hair, int controls) noexcept
{
    g_freeze_hair.store(hair, std::memory_order_relaxed);
    g_hold_controls.store(controls, std::memory_order_relaxed);
}

void timeflow_set_hair_fix(int mode) noexcept
{
    g_hair_mode.store(mode, std::memory_order_relaxed);
}

bool timeflow_install() noexcept
{
    if (!g_fault_veh)
        g_fault_veh = AddVectoredExceptionHandler(1, &fault_handler);
    const Resolved& r = resolved();
    if (!r.time_module || !r.held_latch || !r.pause_bits)
        return false;
    if (!core::hook("pause/time module", sites::kTimeModule.rva, &time_module_detour, &g_orig,
                    sites::kTimeModule.expected))
        return false;
    trace_install();
    // Step-graph mask gate (05n) and skip trace: tested 13:17/13:21, the mask gate held the
    // mask and the stall stayed, so both are off until the step graph is understood.
    // In-car stall traces (signal, barrier, camera paths): off for play; see 05p prompt.
    if (kJobTrace) {
        core::hook("step signal (trace)", 0x002B'5780, &signal_detour, &g_signal_orig,
                   std::span<const uint8_t>(kSignalBytes));
        core::hook("step barrier 38D8 (trace)", 0x0209'6E10, &barrier_detour, &g_barrier_orig,
                   std::span<const uint8_t>(kBarrierBytes));
    }
    // Observation (counts only): the two camera steps and the frame-context drain.
    core::hook("camera step producer", 0x03E5'E330, &camstep_detour, &g_camstep_orig,
               std::span<const uint8_t>(kCamStepBytes));
    core::hook("camera step wait", 0x03E5'EBE0, &camstep2_detour, &g_camstep2_orig,
               std::span<const uint8_t>(kCamStep2Bytes));
    core::hook("flush job body", 0x048B'4840, &flushjob_detour, &g_flushjob_orig,
               std::span<const uint8_t>(kFlushJobBytes));
    core::hook("counter take job body", 0x048B'4A80, &takejob_detour, &g_takejob_orig,
               std::span<const uint8_t>(kTakeJobBytes));
    core::hook("completion job body", 0x048B'4B20, &compjob_detour, &g_compjob_orig,
               std::span<const uint8_t>(kCompJobBytes));
    core::hook("dependency block flush", 0x04E6'F680, &flush_detour, &g_flush_orig,
               std::span<const uint8_t>(kFlushBytes));
    core::hook("busy item register", 0x0007'4780, &register_detour, &g_register_orig,
               std::span<const uint8_t>(kRegisterBytes));
    core::hook("frame context drain", 0x04D9'D900, &drain_detour, &g_drain_orig,
               std::span<const uint8_t>(kDrainBytes));
    if (kJobTrace) {
        core::hook("step graph prepare", 0x0509'B9E0, &prepare_detour, &g_prepare_orig,
                   std::span<const uint8_t>(kPrepareBytes));
        core::hook("step skip (trace)", 0x04E5'3A10, &skip_detour, &g_skip_orig,
                   std::span<const uint8_t>(kSkipBytes));
    }
    if (core::image_matches(kSetAnimRateRva,
                            std::span<const uint8_t>(kSetAnimRateBytes))) {
        g_set_anim_rate = reinterpret_cast<SetAnimRateFn*>(core::image().at(kSetAnimRateRva));
        PSP_INFO("pose: TASK_SET_ANIM_RATE bound at 0x%08X", kSetAnimRateRva);
    } else {
        PSP_WARN("pose: anim-rate site bytes differ; pose freeze is off");
    }
    core::hook("secondary motion pre-step", 0x048B'63F0, &secmotion_detour, &g_secmotion_orig,
               std::span<const uint8_t>(kSecMotionBytes));
    core::hook("game time channel advance", 0x0222'6040, &advance_detour, &g_advance_orig,
               std::span<const uint8_t>(kAdvanceBytes));
    core::hook("vehicle property set", 0x0529'9CA0, &propset_detour, &g_propset_orig,
               std::span<const uint8_t>(kPropSetBytes));
    g_watchdog_thread = CreateThread(nullptr, 0, &watchdog_thread, nullptr, 0, nullptr);
    return g_watchdog_thread != nullptr;
}

void timeflow_set_scale(float scale) noexcept
{
    // Above 1 is the normal case for a long exposure: a slice of the exposure is usually
    // longer than one rendered frame, so each frame has to advance more game time than the
    // wall clock did. Clamping at 1 left every exposure short (the world ran at normal speed
    // and only the sample count bounded it). The ceiling only keeps the stepping sane.
    constexpr float kMaxScale = 12.0f;
    g_scale.store(scale < kMinScale ? static_cast<float>(kMinScale) : (scale > kMaxScale ? kMaxScale : scale),
                  std::memory_order_relaxed);
}

ULONGLONG timeflow_ms_since_pass() noexcept
{
    const ULONGLONG last = g_last_pass_ms.load(std::memory_order_relaxed);
    return last ? GetTickCount64() - last : 0;
}

namespace {
// Suspends one thread just long enough to copy its registers and the committed top of its
// stack (nothing is allocated or logged while it is suspended), then logs its instruction
// pointer and the game and plugin return addresses found on the stack.
bool dump_thread(DWORD tid, const char* what, bool only_game) noexcept
{
    HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, tid);
    if (!th)
        return false;
    if (SuspendThread(th) == static_cast<DWORD>(-1)) {
        CloseHandle(th);
        return false;
    }
    static CONTEXT ctx;
    ctx = CONTEXT{};
    ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    const bool got = GetThreadContext(th, &ctx) != 0;
    static uint64_t slots[2048];
    size_t n = 0;
    if (got) {
        // Only the committed part of the stack is read: a fault here would run every
        // exception handler in the process while the thread is suspended.
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<LPCVOID>(ctx.Rsp), &mbi, sizeof mbi) &&
            mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS))) {
            const uintptr_t region_end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
            const size_t bytes = std::min<size_t>(sizeof slots, region_end - ctx.Rsp) & ~size_t{7};
            std::memcpy(slots, reinterpret_cast<const void*>(ctx.Rsp), bytes);
            n = bytes / 8;
        }
    }
    ResumeThread(th);
    CloseHandle(th);
    if (!got)
        return false;
    const uintptr_t base = core::image().base;
    const uintptr_t end = base + 0x0B06'D000;
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&dump_thread), &self);
    const auto ours = reinterpret_cast<uintptr_t>(self);
    const bool rip_game = ctx.Rip >= base && ctx.Rip < end;
    char line[700];
    int at = std::snprintf(line, sizeof line, "stall: %s %lu rip %s0x%llX stack:", what, tid,
                           rip_game ? "g" : "",
                           static_cast<unsigned long long>(rip_game ? ctx.Rip - base : ctx.Rip));
    int found = 0;
    for (size_t i = 0; i < n && found < 28 && at < static_cast<int>(sizeof line) - 24; ++i) {
        const uint64_t v = slots[i];
        if (v >= base && v < end) {
            at += std::snprintf(line + at, sizeof line - at, " g%llX", static_cast<unsigned long long>(v - base));
            ++found;
        } else if (ours && v >= ours && v < ours + 0x80000) {
            at += std::snprintf(line + at, sizeof line - at, " p%llX", static_cast<unsigned long long>(v - ours));
            ++found;
        }
    }
    if (only_game && !rip_game && found == 0)
        return true;
    PSP_WARN("%s", line);
    return true;
}
} // namespace

void timeflow_dump_update_thread() noexcept
{
    const DWORD tid = g_update_tid.load(std::memory_order_relaxed);
    if (tid)
        dump_thread(tid, "update thread", false);
}

void timeflow_dump_jobs(const char* when) noexcept
{
    // The AI task batch the update waits on (pointer at 0x093F35D8; its pending count at
    // +0x48, its queue flag at +0x5C) and the job scheduler it is handed to (0x0A210CB0),
    // as raw words, for comparing a stalled exposure with one that runs.
    const uintptr_t base = core::image().base;
    const struct { const char* name; uint32_t rva; uint32_t at; uint32_t size; } spots[] = {
        {"batch", 0x093F'35D8, 0x40, 0x40},
        {"scheduler", 0x0A21'0CB0, 0x00, 0xC0},
        {"job pool", 0x0764'A8F0, 0x00, 0x40},
    };
    for (const auto& sp : spots) {
        uint64_t obj = 0;
        if (!core::guarded_copy(&obj, base + sp.rva, sizeof obj) || !obj)
            continue;
        uint32_t words[48]{};
        if (!core::guarded_copy(words, obj + sp.at, sp.size))
            continue;
        char line[600];
        int at = std::snprintf(line, sizeof line, "jobs %s: %s +0x%X:", when, sp.name, sp.at);
        for (uint32_t i = 0; i < sp.size / 4 && at < static_cast<int>(sizeof line) - 12; ++i)
            at += std::snprintf(line + at, sizeof line - at, " %08X", words[i]);
        PSP_INFO("%s", line);
    }
}

void timeflow_dump_lanes(const char* when) noexcept
{
    // The four job queues and their rings and worker slots, as raw words: whether a stuck
    // job sits in a ring (producer != consumer) and whether its workers are parked (flag 0)
    // is what separates a lost wake from a job no worker ever picked up.
    static const uint8_t op_lea[] = {0x48, 0x8D, 0x0D};
    const uintptr_t table = anchor_target(0x050F'6BB7, op_lea, sizeof op_lea, 3, 7);
    if (!table)
        return;
    for (uint32_t i = 0; i < 8; ++i) {
        const uintptr_t lane = table + i * 0x40;
        uint64_t slots = 0, ring = 0;
        uint32_t count = 0, top = 0, cost = 0;
        core::guarded_copy(&slots, lane, sizeof slots);
        core::guarded_copy(&ring, lane + 8, sizeof ring);
        if (i >= 4 && (!ring || ring < 0x10000 || (ring >> 47)))
            continue; // lanes past 3 only when they look real
        core::guarded_copy(&count, lane + 0x14, sizeof count);
        core::guarded_copy(&top, lane + 0x18, sizeof top);
        core::guarded_copy(&cost, lane + 0x1C, sizeof cost);
        char levels[160];
        int at = 0;
        // Each ring level is its own 0x6008 ring past the manager base, and a job pushes
        // into the level its +0xC byte names (the descriptor's +0x14 value, one less per
        // requeue). Only level 0 was dumped first, which is how a job parked at level 4
        // looked like a job in no queue at all.
        for (uint32_t k = 0; ring && k < 8 && k <= top + 1 && at < static_cast<int>(sizeof levels) - 30; ++k) {
            uint32_t prod = 0, cons = 0;
            core::guarded_copy(&prod, ring + k * 0x6008, sizeof prod);
            core::guarded_copy(&cons, ring + k * 0x6008 + 4, sizeof cons);
            at += std::snprintf(levels + at, sizeof levels - at, " L%u:%u/%u", k, prod, cons);
        }
        PSP_INFO("lanes %s: lane%u slots 0x%llX ring 0x%llX count %u top %u cost %u levels%s",
                 when, i, static_cast<unsigned long long>(slots),
                 static_cast<unsigned long long>(ring), count, top, cost, levels);
        const uint32_t n = count < 12 ? count : 12;
        for (uint32_t j = 0; slots && j < n; ++j) {
            uint32_t flag = 0;
            uint64_t ev = 0;
            core::guarded_copy(&flag, slots + j * 0x40 + 0x10, sizeof flag);
            core::guarded_copy(&ev, slots + j * 0x40 + 0x18, sizeof ev);
            // Which OS thread serves this slot: any word of the slot that is a thread
            // handle in this process names it (GetThreadId fails on anything else).
            uint64_t raw[8]{};
            core::guarded_copy(raw, slots + j * 0x40, sizeof raw);
            DWORD tid = 0;
            for (uint64_t v : raw)
                if (v && v < 0x100000 && (v & 3) == 0 && !tid)
                    tid = GetThreadId(reinterpret_cast<HANDLE>(v));
            PSP_INFO("lanes %s: lane%u slot%u flag %u event 0x%llX thread %lu raw %llX %llX %llX "
                     "%llX %llX %llX %llX %llX", when, i, j, flag,
                     static_cast<unsigned long long>(ev), static_cast<unsigned long>(tid),
                     raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7]);
        }
    }
    // Where the wedged job actually lives: every job slot the pool considers live, with
    // the level byte (+0xB) that named the ring it was pushed to.
    uint64_t pool = 0;
    const uint8_t op_r12[] = {0x4C, 0x8B, 0x25};
    // mov r12,[rip+disp] is 7 bytes (3 opcode + 4 displacement): a wrong instruction length
    // here skews the resolved global by whole bytes and every follow-up read is garbage.
    const uintptr_t pool_global = anchor_target(0x0005'48DF, op_r12, sizeof op_r12, 3, 7);
    if (pool_global && core::guarded_copy(&pool, pool_global, sizeof pool) && pool) {
        uint64_t entries = 0;
        uint32_t stride = 0, cap = 0;
        core::guarded_copy(&entries, pool, sizeof entries);
        core::guarded_copy(&stride, pool + 8, sizeof stride);
        core::guarded_copy(&cap, pool + 0xC, sizeof cap);
        PSP_INFO("lanes %s: pool 0x%llX entries 0x%llX stride %u cap %u", when,
                 static_cast<unsigned long long>(pool), static_cast<unsigned long long>(entries),
                 stride, cap);
        if (entries && stride == 0x130 && cap <= 4096) {
            // Typed words for the first slots regardless of any filter: when a batch
            // claims an outstanding job but no slot looks live, the raw layout says
            // which constant is wrong instead of leaving 'no live slots' unexplained.
            for (uint32_t s = 0; s < 6 && s < cap; ++s) {
                uint8_t lvl = 0;
                uint32_t refs = 0, flags = 0;
                uint64_t fn = 0, body = 0;
                core::guarded_copy(&fn, entries + s * stride, sizeof fn);
                core::guarded_copy(&lvl, entries + s * stride + 0xC, 1);
                core::guarded_copy(&refs, entries + s * stride + 0x12C, sizeof refs);
                core::guarded_copy(&flags, entries + s * stride + 0x128, sizeof flags);
                core::guarded_copy(&body, entries + s * stride + 0xB0, sizeof body);
                PSP_INFO("lanes %s: slot%u raw: fn 0x%llX level %u refs %u flags %u body 0x%llX",
                         when, s, static_cast<unsigned long long>(fn), lvl, refs, flags,
                         static_cast<unsigned long long>(body));
            }
            int shown = 0;
            for (uint32_t s = 0; s < cap && shown < 8; ++s) {
                uint32_t refs = 0;
                if (!core::guarded_copy(&refs, entries + s * stride + 0x12C, sizeof refs) || !refs)
                    continue;
                uint8_t lvl = 0, retry = 0, costb = 0;
                uint64_t fn = 0, tags = 0;
                core::guarded_copy(&lvl, entries + s * stride + 0xB, 1);
                core::guarded_copy(&retry, entries + s * stride + 0xC, 1);
                core::guarded_copy(&costb, entries + s * stride + 0xD, 1);
                core::guarded_copy(&fn, entries + s * stride, sizeof fn);
                core::guarded_copy(&tags, entries + s * stride + 0x118, sizeof tags);
                PSP_INFO("lanes %s: pool slot %u fn 0x%llX level %u retry %u cost %u refs %u "
                         "tags 0x%llX",
                         when, s, static_cast<unsigned long long>(fn), lvl, retry, costb, refs,
                         static_cast<unsigned long long>(tags));
                ++shown;
            }
            if (!shown)
                PSP_INFO("lanes %s: pool has no live slots", when);
        }
    }
}

void timeflow_dump_all_threads() noexcept
{
    const DWORD me = GetCurrentThreadId();
    const DWORD update = g_update_tid.load(std::memory_order_relaxed);
    const DWORD pid = GetCurrentProcessId();
    static DWORD tids[1024];
    size_t count = 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return;
    THREADENTRY32 te{};
    te.dwSize = sizeof te;
    for (BOOL ok = Thread32First(snap, &te); ok && count < 1024; ok = Thread32Next(snap, &te))
        if (te.th32OwnerProcessID == pid && te.th32ThreadID != me && te.th32ThreadID != update)
            tids[count++] = te.th32ThreadID;
    CloseHandle(snap);
    PSP_WARN("stall: %zu other threads; those with game code on their stack follow", count);
    for (size_t i = 0; i < count; ++i)
        dump_thread(tids[i], "thread", true);
}

void timeflow_uninstall() noexcept
{
    g_release.store(false, std::memory_order_release);
    watch_disarm();
    if (g_watch_veh) {
        RemoveVectoredExceptionHandler(g_watch_veh);
        g_watch_veh = nullptr;
    }
    g_watchdog_run.store(false, std::memory_order_relaxed);
    if (g_watchdog_thread) {
        WaitForSingleObject(g_watchdog_thread, 1000);
        CloseHandle(g_watchdog_thread);
        g_watchdog_thread = nullptr;
    }
    // Safety net (hot-reload watcher): if the plugin unloads mid-shot, a frozen anim rate
    // must not outlive us. The call is byte-gated and SEH-wrapped and may no-op from this
    // thread (its entity lookup is thread-context sensitive) - worst case the rate stays
    // until the ped respawns, and it is logged either way.
    const uint32_t frozen = g_pose_frozen_id.exchange(0, std::memory_order_acq_rel);
    if (frozen && g_set_anim_rate) {
        uint32_t sent = 0;
        __try {
            for (uint32_t slot = 0; slot < 16; ++slot) {
                g_set_anim_rate(frozen, slot, 0, 0, 0.0f, 0.0f, 1.0f);
                ++sent;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            PSP_WARN("pose: unload-time anim rate restore faulted (id %08X)", frozen);
        }
        PSP_INFO("pose: anim rate restore at unload (id %08X, %u slot call(s))", frozen, sent);
    }
    restore_held(resolved());
}

void timeflow_set_slice(float slice_s) noexcept
{
    g_slice.store(slice_s > 0.0f ? slice_s : 0.0f, std::memory_order_relaxed);
}

double timeflow_game_seconds() noexcept
{
    return static_cast<double>(g_game_ns.load(std::memory_order_relaxed)) * 1e-9;
}

uint32_t timeflow_passes() noexcept { return g_released_passes.load(std::memory_order_relaxed); }

bool timeflow_released() noexcept { return g_release.load(std::memory_order_acquire); }

namespace {
// --- look commit before the first pass (pass 11) ---------------------------------------
// A look/grade change is a fade on the UI stamp clock (0x0A958380), which advances every
// rendered frame even while the world is held: pushed at the shutter it keeps evolving
// THROUGH a long exposure, so early passes carry a different look than late ones (one root
// cause of a wrong-looking exposure). The game's own completion is used, never a direct
// bank write: FadeUpdate 0x03223E70 computes alpha = (clock - stamp) / duration and copies
// bank B (+0x3B0) into bank A (+0x390) at alpha >= 1, zeroing the stamp. Backdating the
// stamp past its duration lands there on the next tick. Duration 0 divides by zero inside
// that function, so a zero/nonsense duration is left alone (the script never sends 0).
void look_commit() noexcept
{
    const uintptr_t base = core::image().base;
    uint64_t obj = 0;
    uint32_t stamp = 0, dur = 0, now = 0;
    if (!core::guarded_copy(&obj, base + sites::kPhotoState.target, 8) || !obj ||
        !core::guarded_copy(&stamp, obj + sites::filter::kFadeStamp, sizeof stamp) ||
        !core::guarded_copy(&dur, obj + sites::filter::kFadeDuration, sizeof dur) ||
        !core::guarded_copy(&now, base + sites::kStampClock, sizeof now))
        return;
    if (stamp == 0 || dur == 0 || dur > 0x0FFF'FFFFu)
        return;
    const uint32_t backdate = now - dur - 1u;
    core::guarded_store(obj + sites::filter::kFadeStamp, &backdate, sizeof backdate);
    PSP_INFO("look: completed a %u-tick grade fade before the first pass", dur);
}
} // namespace

void timeflow_look_commit() noexcept { look_commit(); }

void timeflow_release(bool on) noexcept
{
    if (on) {
        look_commit();
        if (g_pose_on.load(std::memory_order_relaxed)) {
            g_pose_retries.store(0, std::memory_order_relaxed);
            g_pose_req.store(0, std::memory_order_release); // freeze (pose_service)
        }
        g_released_passes.store(0, std::memory_order_relaxed);
        g_rescues.store(0, std::memory_order_relaxed);
        g_game_ns.store(0, std::memory_order_relaxed);
        g_carry = 0.0;
        // A new exposure: the watchdog may report this one again.
        g_wd_logged.store(false, std::memory_order_relaxed);
        g_tr_lines.store(0, std::memory_order_relaxed);
        g_mask_lines.store(0, std::memory_order_relaxed);
        g_skip_lines.store(0, std::memory_order_relaxed);
        g_sig_rel_lines.store(0, std::memory_order_relaxed);
        g_bar_rel.store(0, std::memory_order_relaxed);
        g_drain_lines.store(0, std::memory_order_relaxed);
        g_reg_lines.store(0, std::memory_order_relaxed);
        g_reuse_busy.store(0, std::memory_order_relaxed);
        g_reuse_lines.store(0, std::memory_order_relaxed);
        g_reuse_cbusy.store(0, std::memory_order_relaxed);
        g_block_waits.store(0, std::memory_order_relaxed);
        g_block_timeouts.store(0, std::memory_order_relaxed);
        g_block_lines.store(0, std::memory_order_relaxed);
        g_flush_lines.store(0, std::memory_order_relaxed);
        g_flush_total.store(0, std::memory_order_relaxed);
        for (auto& r : g_run_tab) {
            r.node.store(0, std::memory_order_relaxed);
            r.n.store(0, std::memory_order_relaxed);
        }
        for (auto& r : g_flush_tab) {
            r.owner.store(0, std::memory_order_relaxed);
            r.n.store(0, std::memory_order_relaxed);
        }
        hair_reset();
        {
            // Last running frame time (the clock keeps its last dt while photo mode holds).
            const float last = read_f32(core::image().base + kGameplayClockRva + 0x0C);
            g_ramp_from.store(last > 0.0f && last < kFrameCap ? last : 0.0f,
                              std::memory_order_relaxed);
            g_exact_steps.store(0, std::memory_order_relaxed);
            g_frozen_steps.store(0, std::memory_order_relaxed);
            g_vehicle_steps.store(0, std::memory_order_relaxed);
            g_vehicle_ctx_fixed.store(0, std::memory_order_relaxed);
        g_pose_calls.store(0, std::memory_order_relaxed);
            g_ctrl_held.store(0, std::memory_order_relaxed);
            controls_report("at release");
        }
        trace_summary("at release");
        if (kStallWatch)
            watch_arm();
        g_release.store(true, std::memory_order_release);
    } else {
        g_release.store(false, std::memory_order_release);
        g_slice.store(0.0f, std::memory_order_relaxed);
        if (kStallWatch && !g_wd_logged.load(std::memory_order_relaxed))
            watch_print("at release end");
        watch_disarm();
        if (g_pose_on.load(std::memory_order_relaxed) && g_set_anim_rate) {
            g_pose_retries.store(0, std::memory_order_relaxed);
            g_pose_req.store(1, std::memory_order_release); // restore (pose_service)
        }
        g_rel_end_ms.store(GetTickCount64(), std::memory_order_relaxed);
        g_fault_lines.store(0, std::memory_order_relaxed);
        g_post_logged.store(false, std::memory_order_relaxed);
        camstep_print("at release end");
        hair_summary();
        PSP_INFO("time: %u exact world steps (hook %s), ramp from %.6f s",
                 g_exact_steps.load(std::memory_order_relaxed),
                 g_advance_orig ? "on" : "OFF", g_ramp_from.load(std::memory_order_relaxed));
        PSP_INFO("freeze: %u secondary-motion steps skipped (all %d, player %d); controls: %u "
                 "writes held (hold %d, hook %s, car ctrl %llx)",
                 g_frozen_steps.load(std::memory_order_relaxed), g_freeze_all.load(),
                 g_freeze_hair.load(), g_ctrl_held.load(std::memory_order_relaxed),
                 g_hold_controls.load(), g_propset_orig ? "on" : "OFF",
                 static_cast<unsigned long long>(follow_vehicle_ctrl()));
        PSP_INFO("vehicle hair: %u steps at the world step, %u context steps corrected "
                 "(vehicle_hair %d, in vehicle %s)",
                 g_vehicle_steps.load(std::memory_order_relaxed),
                 g_vehicle_ctx_fixed.load(std::memory_order_relaxed), g_vehicle_hair.load(),
                 follow_in_vehicle() ? "yes" : "no");
        PSP_INFO("pose: %u anim-rate slot call(s) this shot (%s)", g_pose_calls.load(),
                 g_set_anim_rate ? "bound" : "not bound");
        PSP_INFO("time: world ran for %u passes, %.3f s of game time",
                 g_released_passes.load(std::memory_order_relaxed), timeflow_game_seconds());
    }
}

void timeflow_stall_rescue(bool after_shot) noexcept
{
    if (!kBarrierRelease || (!after_shot && !g_release.load(std::memory_order_acquire)))
        return;
    // The first stall of an exposure waits for the 1 s stall dump; after that the same gate
    // stalls every in-car pass, so later ones are released after a short wait, otherwise 40
    // samples at 1.5 s each would run past the capture deadline.
    const ULONGLONG wait = after_shot ? 300
                           : g_wd_logged.load(std::memory_order_relaxed) ? kRescueAgainMs
                                                                         : kRescueAfterMs;
    if (timeflow_ms_since_pass() < wait)
        return;
    // Again every kRescueAgainMs while the same pass stays stalled: run 21:09 released #5,
    // then gate +3A50 (#52) came short later in the same pass and the old once-per-pass rule
    // never released it; at 21:05 all three were short at once and the exposure completed.
    // A step already released is skipped below (state/latch), so a repeat cannot release it
    // twice.
    static std::atomic<ULONGLONG> last_try{0};
    const ULONGLONG now_ms = GetTickCount64();
    const uint32_t pass = g_released_passes.load(std::memory_order_relaxed);
    if (g_rescue_pass.exchange(pass) == pass && now_ms - last_try.load() < kRescueAgainMs)
        return;
    last_try.store(now_ms);
    const uintptr_t base = core::image().base;
    uint64_t g = 0;
    if (!core::guarded_copy(&g, base + 0x093F'35D8, 8) || !g)
        return;
    uint32_t pending = 0, outstanding = 0, count = 0;
    uint64_t table = 0;
    core::guarded_copy(&pending, g + 0x48, 4);
    core::guarded_copy(&outstanding, g + 0xB0, 4);
    core::guarded_copy(&count, g + 0x3C, 4);
    core::guarded_copy(&table, g + 0x40, 8);
    if (!(pending & 0x8000'0000u) || outstanding == 0 || !table) {
        static std::atomic<uint32_t> nb_lines{0};
        if (nb_lines.fetch_add(1) < 3)
            PSP_INFO("rescue: stall without a waiting batch (pending %08X, outstanding %u); left alone",
                 pending, outstanding);
        return;
    }
    int released = 0;
    for (int k = 0; k < 3; ++k) {
        const BarrierGate& gate = kGates[k];
        uint16_t left = 0;
        uint32_t index = 0;
        core::guarded_copy(&left, g + gate.count_off, 2);
        core::guarded_copy(&index, g + gate.index_off, 4);
        if (left == 0 || index >= count)
            continue;
        uint64_t step = 0;
        uint32_t state = 0;
        uint8_t mode = 0, latch = 0;
        core::guarded_copy(&step, table + uint64_t(index) * 8, 8);
        if (!step)
            continue;
        core::guarded_copy(&mode, step + 0xE0, 1);
        core::guarded_copy(&state, step + 0xF0, 4);
        core::guarded_copy(&latch, step + 0xF6, 1);
        if (state != 1 || (latch & 1)) {
            static std::atomic<uint32_t> skip_lines{0};
            if (skip_lines.fetch_add(1) < 6)
                PSP_INFO("rescue: gate +%X short by %u but step #%u is state %u latch %u; left alone",
                     gate.count_off, left, index, state, latch);
            continue;
        }
        uint8_t bytes[20]{};
        if (!core::guarded_copy(bytes, base + gate.fn_rva, sizeof bytes) ||
            std::memcmp(bytes, kSlotFnBytes[k], sizeof bytes) != 0) {
            PSP_WARN("rescue: slot fn at 0x%X does not match; not released", gate.fn_rva);
            continue;
        }
        PSP_WARN("rescue: world stalled %llu ms; barrier +%X short by %u, releasing step #%u "
                 "(mode %u) through the game's own gate fn 0x%X",
                 static_cast<unsigned long long>(timeflow_ms_since_pass()), gate.count_off, left,
                 index, mode, gate.fn_rva);
        reinterpret_cast<uint8_t (*)()>(base + gate.fn_rva)();
        ++released;
        g_rescues.fetch_add(1, std::memory_order_relaxed);
    }
    static std::atomic<uint32_t> idle_lines{0};
    if (released)
        idle_lines.store(0);
    else if (idle_lines.fetch_add(1) < 3)
        PSP_INFO("rescue: stall with no short barrier (outstanding %u); nothing released",
                 outstanding);
}

uint32_t timeflow_rescues() noexcept { return g_rescues.load(std::memory_order_relaxed); }

uint32_t timeflow_block_waits() noexcept { return g_block_waits.load(std::memory_order_relaxed); }

} // namespace game
