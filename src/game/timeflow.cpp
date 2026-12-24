#include "game/timeflow.hpp"

#include "core/hooks.hpp"
#include "core/image.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"
#include "core/trace.hpp"
#include "game/follow.hpp"
#include "game/hair_shapes.hpp"
#include "game/photo_mode.hpp"
#include "game/resolve.hpp"
#include "game/sites.hpp"

#include <windows.h>
#include <immintrin.h>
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
std::atomic<uint64_t> g_shot_id{0}; // one more for every exposure
// Cleared when photo mode asks to close (its clear latch), so the hold is not put back.
bool g_hold_wanted = true;
// Time scale for released passes: each pass then advances the world by
// scale x the real frame time, so every rendered frame is one slice of the exposure.
std::atomic<float> g_scale{1.0f};
constexpr int kChannels = 7;
std::atomic<float> g_slice{0.0f};
// Real-time exposure: no slices, the game's own frame times at normal speed. Everything that
// asks for a slice above 0 (hair, cutscenes, exact steps) then stands aside by itself.
std::atomic<bool> g_real_time{false};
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
void body_log_pass() noexcept;
// TASK_SET_ANIM_RATE's body 0x04C03F00: set an anim-rate slot on a ped. Declared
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
// The clock step (advance_detour) clamps the raw frame time to [floor, 1/15 s] BEFORE multiplying by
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
            // 0x5098940 until the game's hang watchdog, with the +3A50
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
                    if (core::log_debug())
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
            if (!core::log_debug())
                continue;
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
        if (!core::log_debug())
            continue;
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
            PSP_DEBUG("barriers at the stall: +3900 %u +3970 %u +39E0 %u +3A50 %u", c0, c1, c2, c3);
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
                    PSP_DEBUG("busy counters at the stall: %08X %08X %08X %08X %08X",
                             c[0], c[1], c[2], c[3], c[4]);
            }
            PSP_DEBUG("hold bytes at the stall: paused %u menu pause %u pause flags %02X "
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
                PSP_DEBUG("frame context at the stall: 0x%llX mode %u busy %u target %s ring %u/%u "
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
    // done (0x4E53A50), so the batch launched for it
    // (0x509B3E0, +0x48 += 1) waits forever: the in-car stall, caught by a
    // write watch on the batch's pending count. The originals are put back once, when the
    // release ends.
    // In real time the game is to see nothing but normal play, so there it stays open.
    const bool real_time = g_real_time.load(std::memory_order_relaxed);
    const bool continuing =
        (kKeepHoldAcrossPasses || real_time) && g_release.load(std::memory_order_acquire) && g_held.active;
    if (!continuing)
        restore_held(r);
    if (!g_release.load(std::memory_order_acquire))
        return g_orig();
    // Photo mode asking to close: its one-frame clear latch is set before the pass.
    uint8_t clear = 0;
    g_hold_wanted = !(r.pause_latch_clear && core::guarded_copy(&clear, r.pause_latch_clear, 1) && clear);
    if (!g_hold_wanted)
        PSP_DEBUG("time: photo mode closing during a long exposure; its hold is not put back");
    Held held;
    if (continuing) {
        // Keep photo mode's originals from the first pass; what is there now is our zero.
        held = g_held;
        held.active = false;
        if (!g_hold_wanted) // photo mode closed: nothing to put back at the end either
            held.latch = held.bits = 0;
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
    if (slice > 0.0f || real_time)
        body_log_pass();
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
        const float sc = real_time ? 1.0f : g_scale.load(std::memory_order_relaxed);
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
                core::log_some(n <= 16 || (n % 64u) == 0, "pass %u: slice %.6f advanced %.6f carry %+.6f", n,
                               slice, advanced, g_carry);
            } else if (real_time) {
                const uint32_t n = g_released_passes.load(std::memory_order_relaxed) + 1;
                core::log_some(n <= 40 || (n % 64u) == 0, "pass %u: real time, advanced %.6f", n, advanced);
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
        PSP_DEBUG("jobtrace: kick #%u tid %lu batch 0x%llX pending %08X -> %08X mode %u",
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
        PSP_DEBUG("jobtrace: submit from kick tid %lu ret 0x%llX a1 0x%llX a2 0x%llX "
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
        PSP_DEBUG("jobtrace: body #%u tid %lu batch 0x%llX pending %08X -> %08X", n,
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
        PSP_DEBUG("jobtrace: wait tid %lu batch 0x%llX vt g%llX slot40 g%llX pending %08X", GetCurrentThreadId(),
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
    uint64_t job;   // at the add: the job handed to the scheduler (rcx)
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
    PSP_DEBUG("watch: %s the pending-count write watch on %d threads (0x%llX)",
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
    PSP_DEBUG("watch: busy counters 0x%llX (DR0 counter 4), DR1 %s 0x%llX",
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
    PSP_DEBUG("watch %s: %u writes (48 = busy counter 4, B0 = busy counter 3)", when,
             g_watch_count.load());
    for (uint32_t i = 0; i < n; ++i) {
        const WatchHit& h = g_watch_hits[i];
        const bool g = h.rip >= base && h.rip < end;
        PSP_DEBUG("watch %s: #%u %s tid %lu rip %s0x%llX value %08X stack g%llX g%llX g%llX g%llX",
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
    if (core::log_debug() && g_release.load(std::memory_order_acquire) && owner) {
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
            PSP_DEBUG("flush: released pass, owner 0x%llX phase %u",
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
    PSP_DEBUG("watch %s: %s node 0x%llX ran %u time(s) (threads %u, %u)", when, what,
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

thread_local uint64_t t_take_node = 0; // the take this thread is in

uint8_t takejob_detour(uint64_t node)
{
    run_note(node);
    const uint64_t outer = t_take_node;
    t_take_node = node;
    const uint8_t done = g_takejob_orig(node);
    t_take_node = outer;
    return done;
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
            PSP_DEBUG("watch %s: at its add r15b %u c5 %u c6 %u; job 0x%llX scheduler lane %u "
                     "level %u; added %lld ms before the last watched write, %lld ms before now",
                     when, a.r15b, a.c5, a.c6, static_cast<unsigned long long>(a.job), a.jlane,
                     a.jlevel,
                     static_cast<long long>((last - a.tick) * 1000 / f.QuadPart),
                     static_cast<long long>((q.QuadPart - a.tick) * 1000 / f.QuadPart));
            // That lane's header and rings, wherever it is (the lane dump covers 0..3 only).
            const uintptr_t lanes = core::image().base + 0x071B'FD00;
            uint64_t hdr[8]{};
            core::guarded_copy(hdr, lanes + a.jlane * 0x40ull, sizeof hdr);
            PSP_DEBUG("watch %s: lane %u header %llX %llX %llX %llX %llX %llX %llX %llX", when,
                     a.jlane, hdr[0], hdr[1], hdr[2], hdr[3], hdr[4], hdr[5], hdr[6], hdr[7]);
            uint64_t jw[8]{};
            core::guarded_copy(jw, a.job, sizeof jw);
            PSP_DEBUG("watch %s: job now %llX %llX %llX %llX %llX %llX %llX %llX", when, jw[0],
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
                PSP_DEBUG("watch %s: phase byte at the add %u, now %u; owner (item+0x98) 0x%llX; "
                         "flushes of that owner during the pass: %u (last at phase %u)",
                         when, a.phase, ph_now, static_cast<unsigned long long>(a.owner),
                         flush_count_for(a.owner), flush_last_phase_for(a.owner));
                const uint64_t lt = flush_last_tick_for(a.owner);
                LARGE_INTEGER fq;
                QueryPerformanceFrequency(&fq);
                if (lt)
                    PSP_DEBUG("watch %s: owner's last flush was %lld us %s the add", when,
                             static_cast<long long>(
                                 (lt > a.tick ? lt - a.tick : a.tick - lt) * 1000000 / fq.QuadPart),
                             lt > a.tick ? "AFTER" : "before");
            }
            // 0x0074780's node block: each node is {fn +0, pending u16 +8, successor count
            // +0xA, lane +0xB, level +0xC, successors from +0x10}. 0x48B4A80 (the counter
            // take) is the node at +0x1C8; the job runner 0x221C1F0 snapshots a node's successor
            // list before running it, then lock-decs each and submits/enqueues at zero.
            for (uint32_t off : {0x38u, 0xE8u, 0x140u, 0x1C8u, 0x210u, 0x250u}) {
                uint64_t nw[6]{};
                if (!core::guarded_copy(nw, a.r14 + off, sizeof nw))
                    continue;
                const uint16_t pend = static_cast<uint16_t>(nw[1]);
                const uint8_t cnt = static_cast<uint8_t>(nw[1] >> 16),
                              ln = static_cast<uint8_t>(nw[1] >> 24),
                              lv = static_cast<uint8_t>(nw[1] >> 32);
                PSP_DEBUG("watch %s: node r14+%X fn %llX pending %u successors %u lane %u level %u "
                         "-> %llX %llX %llX %llX",
                         when, off, rv(nw[0]), pend, cnt, ln, lv, rv(nw[2]), rv(nw[3]), rv(nw[4]),
                         rv(nw[5]));
            }
            run_print(when, "flush job (r14+0x140)", a.r14 + 0x140);
            run_print(when, "counter take (r14+0x1C8)", a.r14 + 0x1C8);
            PSP_DEBUG("watch %s: r14 0x%llX; frame-done node at the add 0x%llX (now fn %llX "
                         "word8 %llX word10 %llX); frame-done node now 0x%llX (fn %llX word8 %llX "
                         "word10 %llX)",
                         when, static_cast<unsigned long long>(a.r14),
                         static_cast<unsigned long long>(a.fnode), rv(aw[0]), aw[1], rv(aw[2]),
                         static_cast<unsigned long long>(fnow), rv(fw[0]), fw[1], rv(fw[2]));
            }
            PSP_DEBUG("watch %s: job +1D0: %llX %llX %llX %llX %llX %llX %llX %llX", when,
                     rv(dl[0]), rv(dl[1]), rv(dl[2]), rv(dl[3]), rv(dl[4]), rv(dl[5]), rv(dl[6]),
                     rv(dl[7]));
            PSP_DEBUG("watch %s: job +210: %llX %llX %llX %llX %llX %llX %llX %llX", when,
                     rv(dl[8]), rv(dl[9]), rv(dl[10]), rv(dl[11]), rv(dl[12]), rv(dl[13]),
                     rv(dl[14]), rv(dl[15]));
            for (int k = 1; k < 16; ++k) {
                const uint64_t v = dl[k];
                if (v < 0x10000 || (v >> 47) || (v >= ib && v < ib + 0x0B06'D000))
                    continue;
                uint64_t lw[3]{};
                if (!core::guarded_copy(lw, v, sizeof lw))
                    continue;
                PSP_DEBUG("watch %s:   link +%X -> 0x%llX fn %llX word8 %llX word10 %llX", when,
                         0x1D0 + k * 8, static_cast<unsigned long long>(v), rv(lw[0]), lw[1],
                         rv(lw[2]));
            }
        }
        for (uint32_t k = 0; k < n; ++k)
            if (g_watch_hits[k].item == a.item)
                PSP_DEBUG("watch %s:   #%u %c tid %lu r15b %u c5 %u c6 %u stack g%llX g%llX", when, k,
                         g_watch_hits[k].dir > 0 ? '+' : '-',
                         static_cast<unsigned long>(g_watch_hits[k].tid), g_watch_hits[k].r15b,
                         g_watch_hits[k].c5, g_watch_hits[k].c6,
                         static_cast<unsigned long long>(g_watch_hits[k].st[0]),
                         static_cast<unsigned long long>(g_watch_hits[k].st[1]));
        PSP_DEBUG("watch %s: UNMATCHED item 0x%llX (balance %d, hit #%u tid %lu) lane %u c5 %u c6 %u "
                 "d2 %u stack g%llX g%llX g%llX g%llX",
                 when, static_cast<unsigned long long>(a.item), bal, i,
                 static_cast<unsigned long>(a.tid), lane, c5, c6, d2,
                 static_cast<unsigned long long>(a.st[0]), static_cast<unsigned long long>(a.st[1]),
                 static_cast<unsigned long long>(a.st[2]), static_cast<unsigned long long>(a.st[3]));
        PSP_DEBUG("watch %s: item +240: %llX %llX %llX %llX %llX %llX %llX %llX", when,
                 rel(w[0]), rel(w[1]), rel(w[2]), rel(w[3]), rel(w[4]), rel(w[5]), rel(w[6]),
                 rel(w[7]));
        uint64_t v0 = 0;
        core::guarded_copy(&v0, a.item, 8);
        PSP_DEBUG("watch %s: item vtable g%llX +260: %llX %llX %llX %llX", when, rel(v0),
                 rel(w[8]), rel(w[9]), rel(w[10]), rel(w[11]));
    }
    PSP_DEBUG("watch %s: %d unmatched busy item(s) listed", when, shown);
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
    PSP_DEBUG("jobtrace %s: kicks %u, submits from a kick %u (last ret 0x%llX), bodies %u", when,
             g_tr_kicks.load(), g_tr_submits.load(),
             static_cast<unsigned long long>(g_tr_last_ret.load()), g_tr_bodies.load());
    if (const uint64_t b = g_tr_wait_batch.load())
        PSP_DEBUG("jobtrace %s: tid %lu is waiting on batch 0x%llX (vt g%llX, slot40 g%llX, "
                 "pending %08X at entry, %08X now)",
                 when, static_cast<unsigned long>(g_tr_wait_tid.load()),
                 static_cast<unsigned long long>(b),
                 static_cast<unsigned long long>(g_tr_wait_vt.load()),
                 static_cast<unsigned long long>(g_tr_wait_slot.load()), g_tr_wait_pending.load(),
                 pending_of(b));
}

// --- step-graph systems mask gate (05n) ---------------------------------------
// The step launch (0x509B3E0) recomputes the graph's available-systems mask (u16 at
// +0x5E, one bit per system entry at +0x68 whose byte +28 is set) in its prepare
// (0x509B9E0 -> 0x509BA10), then filters deferred steps with it (0x509B890). A filtered
// step lands in skip_or_report (0x4E53A10), which for a mode-3 step returns WITHOUT
// reporting the step done (0x4E53A50), so the launch never completes and the update waits on the main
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
        PSP_DEBUG("steps: main batch launch during a released pass: systems mask %04X "
                 "(before the release %04X)%s",
                 mask, saved, want != mask ? "; kept the missing systems on" : "");
    return r;
}

// skip_or_report (0x4E53A10): every launch-time filter-out lands here; a mode-3 step
// returns without reporting done (05n). Logged for the main batch during a release.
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
            PSP_DEBUG("steps: skip step 0x%llX mode %u e1 %02X e2 %02X req %04X",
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
    PSP_DEBUG("steps %s: graph 0x%llX pending %08X outstanding %u mask %04X steps %u", when,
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
            PSP_DEBUG("steps %s: #%u 0x%llX mode %u state %u f4 %02X f6 %02X f8 %02X deps %u/%u "
                     "sys %u occ %u owner %s vt 0x%llX",
                     when, i, static_cast<unsigned long long>(st), b[0], state, b[0x14], b[0x16],
                     b[0x18], dep[0], dep[1], sys, occ,
                     owner == g ? "main" : (owner ? "other" : "none"),
                     static_cast<unsigned long long>(rel(vt)));
        }
    }
    // 05r: the step runner (0x63CD0) does lock inc word [x+8] for every header x in a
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
            PSP_DEBUG("steps %s: gate+39D8 producer #%u hash %08X body %s0x%llX flags %08X "
                     "(%s) mode %u state %u hdr %u latch %u list %u",
                     when, i, hash, in ? "g" : "",
                     static_cast<unsigned long long>(in ? body - base : body), flags,
                     (flags & 8) ? "sync" : "job", mode, state, hdr, latch, n);
        }
        uint16_t left = 0;
        core::guarded_copy(&left, g + 0x39E0, 2);
        PSP_DEBUG("steps %s: gate+39D8 has %u producers listed, %u arrival(s) still owed", when,
                 carriers, left);
    }
    PSP_DEBUG("steps %s: state histogram 0:%u 1:%u 2:%u 3:%u other:%u", when, hist[0], hist[1],
             hist[2], hist[3], hist[4]);
    uint64_t pump_graph = 0;
    core::guarded_copy(&pump_graph, base + 0x0AB7'60A0, 8);
    PSP_DEBUG("steps %s: pump callback graph *(0xAB760A0) = 0x%llX (%s main)", when,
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
    PSP_DEBUG("steps %s: graph-job pool 0x%llX entries 0x%llX stride %u cap %u", when,
             static_cast<unsigned long long>(pool), static_cast<unsigned long long>(entries),
             stride, cap);
    if (!entries || stride < 0x20 || stride > 0x4000 || cap == 0 || cap > 8192)
        return;
    for (uint32_t k = 0; k < 4 && k < cap; ++k) {
        uint32_t w[16]{};
        core::guarded_copy(w, entries + k * stride, sizeof w);
        PSP_DEBUG("steps %s: graph-job slot%u raw %08X %08X %08X %08X %08X %08X %08X %08X", when,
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
        PSP_DEBUG("steps %s: graph-job live slot %u refs %u fn 0x%llX body 0x%llX", when, k, refs,
                 static_cast<unsigned long long>(rel(fn)), static_cast<unsigned long long>(rel(body)));
        ++shown;
    }
    if (!shown)
        PSP_DEBUG("steps %s: graph-job pool has no live slot (tail refcount view)", when);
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
    if (core::log_debug() && g_release.load(std::memory_order_acquire)) {
        g_drain_calls.fetch_add(1, std::memory_order_relaxed);
        if (g_drain_lines.fetch_add(1, std::memory_order_relaxed) < 12) {
            uint32_t head = 0, tail = 0;
            core::guarded_copy(&head, ctx + 0x2C, 4);
            core::guarded_copy(&tail, ctx + 0x30, 4);
            PSP_DEBUG("drain: released pass, ctx 0x%llX head %u tail %u tid %lu ret g0x%llX",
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
// What goes wrong at a +3A50 stall (2026-12-23, every logged one): the job runner 0x221C1F0
// calls a node's fn and only then counts down the nodes after it (0x221C2C2). A registration
// made in between sets the completion's pending word (+0x218) back to 0 and then 1; the late
// count-down starts the completion, and the count-down of its own take finds 0, leaves 0xFFFF
// and starts nothing. One completion of two is lost and the gate stays one short.
// Waiting here for that count-down is NOT the way (0.4.35): all 41 such waits ran out, in
// blocks that were fine, and held the game's workers until the world stopped for good. So the
// lost completion is found by its 0xFFFF and the gate released early: see lost_completion.
// Log only: registrations made with the word still 1, and those of them made from inside the
// block's own take, which no wait could ever have seen finish.
std::atomic<uint32_t> g_early_regs{0}, g_early_inside{0};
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
            if (RunRec* who = run_slot(r14 + 3, true)) { // last item, for unfinished_blocks
                who->tid0.store(static_cast<uint32_t>(item), std::memory_order_relaxed);
                who->tid1.store(static_cast<uint32_t>(item >> 32), std::memory_order_relaxed);
                who->n.store(g_released_passes.load(std::memory_order_relaxed),
                             std::memory_order_relaxed);
            }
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
            if (nc_prev && p210 == 1) {
                g_early_regs.fetch_add(1, std::memory_order_relaxed);
                if (t_take_node == r14 + 0x1C8)
                    g_early_inside.fetch_add(1, std::memory_order_relaxed);
            }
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
                    PSP_DEBUG("busy register: item 0x%llX waited %lld us for block 0x%llX's last "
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

// Rescues made early because of a lost completion.
std::atomic<uint32_t> g_early_rescues{0};

// Whether a completion of this pass is lost: every take of the block ran, a completion did not,
// and its pending word went below zero. Nothing in the game starts it any more, so there is no
// use in waiting for the +3A50 gate.
bool lost_completion(uint32_t pass) noexcept
{
    for (const RunRec& r : g_run_tab) {
        const uint64_t node = r.node.load(std::memory_order_acquire);
        if ((node & 7) != 3 || r.n.load(std::memory_order_relaxed) != pass)
            continue;
        const uint64_t r14 = node - 3;
        const auto count = [](uint64_t key) {
            const RunRec* rec = run_slot(key, false);
            return rec ? rec->n.load(std::memory_order_relaxed) : 0u;
        };
        uint16_t word = 0;
        if (count(r14 + 0x210) < count(r14 + 2) && count(r14 + 0x1C8) >= count(r14 + 1) &&
            core::guarded_copy(&word, r14 + 0x218, 2) && word == 0xFFFF)
            return true;
    }
    return false;
}

// The +3A50 gate counts down once per block completion (+0x210). Lists the blocks whose
// completion, or the counter take before it, ran fewer times than it was built in this shot:
// at a stall one of them is what the gate still waits for. Log only.
void unfinished_blocks(const char* when) noexcept
{
    uint32_t blocks = 0, open = 0, lines = 0;
    for (const RunRec& r : g_run_tab) {
        const uint64_t node = r.node.load(std::memory_order_acquire);
        if ((node & 7) != 3)
            continue;
        ++blocks;
        const uint64_t r14 = node - 3;
        const auto count = [](uint64_t key) {
            const RunRec* rec = run_slot(key, false);
            return rec ? rec->n.load(std::memory_order_relaxed) : 0u;
        };
        const uint32_t regs = count(r14 + 1), takes = count(r14 + 0x1C8);
        const uint32_t built = count(r14 + 2), ran = count(r14 + 0x210);
        if (takes >= regs && ran >= built)
            continue;
        ++open;
        if (++lines > 8)
            continue;
        uint16_t p140 = 0, p1c8 = 0, p210 = 0;
        core::guarded_copy(&p140, r14 + 0x148, 2);
        core::guarded_copy(&p1c8, r14 + 0x1D0, 2);
        core::guarded_copy(&p210, r14 + 0x218, 2);
        const uint64_t item = r.tid0.load(std::memory_order_relaxed) |
                              uint64_t(r.tid1.load(std::memory_order_relaxed)) << 32;
        uint64_t vt = 0;
        core::guarded_copy(&vt, item, 8);
        const uintptr_t base = core::image().base;
        PSP_DEBUG("unfinished %s: block 0x%llX item 0x%llX (type g%llX) last in pass %u; "
                 "registrations %u takes %u, completions built %u ran %u; pending +140 %u "
                 "+1C8 %u +210 %u",
                 when, static_cast<unsigned long long>(r14),
                 static_cast<unsigned long long>(item),
                 static_cast<unsigned long long>(
                     vt >= base && vt - base < core::image().size ? vt - base : 0),
                 r.n.load(std::memory_order_relaxed), regs, takes, built, ran, p140, p1c8, p210);
    }
    PSP_DEBUG("unfinished %s: %u of %u blocks used in this shot", when, open, blocks);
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
        if (g_fn_lines.fetch_add(1, std::memory_order_relaxed) < 6 ||
            (rel && pend && g_fn_rel_pending.load(std::memory_order_relaxed) <= 8))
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
    PSP_DEBUG("drain %s: %u calls during released passes", when, g_drain_calls.load());
    PSP_DEBUG("busy register %s: released calls %u, duplicates not made %u; normal-play "
             "duplicates %u",
             when, g_reg_rel_calls.load(), g_reg_rel_dupes.load(), g_reg_normal_dupes.load());
    PSP_DEBUG("busy register %s: blocks reused while their last chain was in flight: %u (waited "
             "%u, timed out %u); reused while the last completion C had not run: %u, not counted "
             "down: %u (from inside its take: %u); rescues so far %u, early %u",
             when, g_reuse_busy.load(), g_block_waits.load(), g_block_timeouts.load(),
             g_reuse_cbusy.load(), g_early_regs.load(), g_early_inside.load(), timeflow_rescues(),
             g_early_rescues.load());
    PSP_DEBUG("busy register %s: frame-done node still pending at registration: normal %u of "
             "%u, released %u of %u",
             when, g_fn_norm_pending.load(), g_fn_norm_total.load(), g_fn_rel_pending.load(),
             g_fn_rel_total.load());
    PSP_DEBUG("camera steps %s: sub-graph producer paused path %u, normal %u; camera wait "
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
            PSP_DEBUG("signal %s: main step #%u from %s0x%llX tid %lu", rel ? "released" : "normal",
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
        PSP_DEBUG("barrier 38D8 %s: count %u tid %lu stack%s", rel ? "released" : "normal", cnt,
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
// without a count through the slot's own fn (0x20975B0/D0/F0 -> the step release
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
// Trap (pass 11): 0x04F4B6F0 is NOT a barrier arm. It is a 63-byte
// renderer-record leaf that initialises one 0x40-byte record inside a 40-record array;
// calling it as a barrier release corrupts that array. The real pair is
// the arm 0x009DE520 + the arrival 0x02096E10 (lock dec [graph+0x39E0]; at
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
    if (!core::log_debug())
        return EXCEPTION_CONTINUE_SEARCH;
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
// component pre-step (0x48B63F0) from its caller's step context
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
// bytes. The player's components are then not simulated during released passes: the pre-step
// is skipped, and the submit (vf5 0x48B64A0) queues the job with a step of zero.
// `freeze_player_hair` under [photo].
// freeze_all_hair (default 1): skip EVERY secondary-motion step during the shot window,
// not just owner-matched ones. The 2026-12-20 field log proved the owner heuristic below
// matched 0 of 64+ components ("other (no link)" on every verdict) and a missed component
// then whipped through 25..90 ms caller steps per pass against an 8.3 ms world slice.
std::atomic<int> g_freeze_all{1};
std::atomic<int> g_freeze_hair{1};
std::atomic<uint32_t> g_frozen_steps{0}, g_zero_submits{0};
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
        PSP_DEBUG("freeze: comp %llx owner %llx container %llx -> %s (%s; ped %llx id %08X)",
                 static_cast<unsigned long long>(self), static_cast<unsigned long long>(owner),
                 static_cast<unsigned long long>(container), player ? "PLAYER" : "other",
                 how == 1 ? "owner is ped" : how == 2 ? "ped pointer in owner" :
                 how == 3 ? "ped id in owner" : "no link",
                 static_cast<unsigned long long>(ped), ped_id);
    }
    return player;
}

// Set by an exposure with frozen hair, until photo mode is left. When the freeze ended with
// the exposure, the hair snapped before the next photo could be framed (0.4.23): the first job
// after it sees all the ground the character covered since the last one, and its new frame is
// simulated even while the game is paused (0x2BD398A).
std::atomic<bool> g_hair_keep{false};
std::atomic<uint32_t> g_keep_jobs{0}, g_keep_calls{0}, g_keep_fresh{0};
std::atomic<uint32_t> g_keep_session{1}; // counts the times the hair was let go

bool hair_kept_after_shot() noexcept
{
    if (!g_hair_keep.load(std::memory_order_acquire))
        return false;
    bool held = false;
    if (photo_camera_live() || (read_world_held(held) && held))
        return true;
    if (g_hair_keep.exchange(false, std::memory_order_acq_rel)) {
        g_keep_session.fetch_add(1, std::memory_order_relaxed);
        PSP_DEBUG("hair: let go after photo mode (since the exposure: %u job steps held, %u "
                 "set-ups, %u with a new frame)",
                 g_keep_jobs.load(std::memory_order_relaxed),
                 g_keep_calls.load(std::memory_order_relaxed),
                 g_keep_fresh.load(std::memory_order_relaxed));
    }
    return false;
}

// Whether this component is not to be simulated in the current pass. Asked by the pre-step and
// again by the submit, so both decide the same way.
bool hair_step_frozen(uint64_t self) noexcept
{
    if (!self)
        return false;
    if (!g_release.load(std::memory_order_acquire)) {
        if (!hair_kept_after_shot())
            return false;
    } else if (!(g_slice.load(std::memory_order_relaxed) > 0.0f)) {
        return false;
    }
    if (g_freeze_all.load(std::memory_order_relaxed))
        return true;
    if (!g_freeze_hair.load(std::memory_order_relaxed))
        return false;
    uint64_t owner = 0;
    return core::guarded_copy(&owner, self + 0x38, 8) && owner_is_player(owner, self);
}

// Submit step (vf5 0x48B64A0): the only place the hair job is queued. It passes on whatever
// step this+0x50 holds, whether or not the pre-step ran, so skipping the pre-step alone does
// not freeze anything: the job still runs, with an old step.
// The job is still queued. 0.4.19 left it out and the game crashed after a stall rescue in its
// first exposure. The cause is not known: the same stall (+3A50 one short) also happens with
// every job queued, and with the freeze off (0.4.20).
// So a frozen component's job is queued with a step of zero, which the simulation handles
// itself: the strand step 0x429D220 (tests at 0x429E62F, 0x429E844) then takes no wind and no
// motion of the head, and leaves the solve flag (frame+0x1F4) off, while the strands it
// already has are still written out (frame+0x1F5).
// The signature is longer than the pre-step's because their first 16 bytes are the same.
constexpr uint8_t kSecSubmitBytes[] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0xF6,
                                       0x41, 0x54, 0x01, 0x48, 0x8B, 0x79, 0x40, 0x48,
                                       0x89, 0xD6, 0x48, 0x89, 0xCB};
SecMotionFn* g_secsubmit_orig = nullptr;

uint64_t secsubmit_detour(uint64_t self, uint64_t ctx, uint64_t a3, uint64_t a4)
{
    if (hair_step_frozen(self)) {
        const float zero = 0.0f; // the pre-step sets the field again once passes run normally
        if (core::guarded_store(self + 0x50, &zero, sizeof zero))
            g_zero_submits.fetch_add(1, std::memory_order_relaxed);
    }
    return g_secsubmit_orig(self, ctx, a3, a4);
}

uint64_t secmotion_detour(uint64_t self, uint64_t ctx, uint64_t a3, uint64_t a4)
{
    // Frozen (freeze_all_hair, or the player's own with freeze_player_hair): no pre-step runs
    // during a released window. The owner match found nothing in the 2026-12-20 field log
    // (64+ components, all "no link"), hence freeze-all as the default. This skip only keeps
    // the component's inputs as they were; secsubmit_detour is what stops the hair.
    if (hair_step_frozen(self)) {
        if (!g_release.load(std::memory_order_acquire))
            g_keep_jobs.fetch_add(1, std::memory_order_relaxed);
        g_frozen_steps.fetch_add(1, std::memory_order_relaxed);
        return 1;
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
        PSP_DEBUG("hair: pass %u comp %llx ctx dt %.6f main %.6f unscaled %.6f fixed %.6f "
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

// --- the hair stage on the graphics card (log only) ---------------------------------------
// With every job above queued at a zero step the hair on screen still moved (0.4.20, both
// shots), so the strands also move after them. 0x4ED92D0(object, record) sets one hair
// instance up for the compute passes of the frame: it picks which passes run (record+0xE8..
// 0xEB) and how many solver rounds (record+0xE5). The step it uses is the instance's stored
// one (object+0x3C); the gameplay clock's (0xABBEF4C) only goes into the round count. Runs on
// game workers. The log hook writes no game memory.
constexpr uint32_t kGpuHairRva = 0x04ED'92D0;
constexpr uint8_t kGpuHairBytes[] = {0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83,
                                     0xEC, 0x60, 0xC5, 0x78, 0x29, 0x4C, 0x24, 0x50,
                                     0xC5, 0x78, 0x29, 0x44, 0x24, 0x40};
using GpuHairFn = void(uint64_t, uint64_t);
GpuHairFn* g_gpuhair_orig = nullptr;
constexpr float kGpuHairNear = 8.0f; // metres from the camera; the subject is the closest
constexpr uint32_t kGpuHairLines = 72;
struct GpuHairSample {
    uint64_t object = 0;
    float at[3]{}; // from the camera, world axes
    float distance = 0.0f, clock_dt = 0.0f, cpu_dt = 0.0f, stored_dt = 0.0f, used_dt = 0.0f;
    uint8_t shared = 0, object_flags[2]{}, object_214 = 0, rounds = 0;
    uint8_t before[4]{}, after[4]{};
};
SRWLOCK g_gpuhair_lock = SRWLOCK_INIT;
GpuHairSample g_gpuhair_held[4]; // last set-up of the near instances while the world is held
ULONGLONG g_gpuhair_held_ms[4]{};
std::atomic<uint32_t> g_gpuhair_calls{0}, g_gpuhair_near{0}, g_gpuhair_lines{0},
    g_gpuhair_step{0}, g_gpuhair_solve{0}, g_gpuhair_rounds{0};

// One piece of the subject's hair, followed through the exposure to see the head move.
SRWLOCK g_head_lock = SRWLOCK_INIT;
uint64_t g_head_object = 0;
float g_head_at[3]{};
bool g_head_have = false;
// The first stepped piece near it (the followed one may be a piece that never moves).
std::atomic<uint64_t> g_ride_object{0};

float half_to_float(uint16_t h) noexcept
{
    const int e = (h >> 10) & 31, m = h & 1023;
    const float v = e ? std::ldexp(1.0f + m / 1024.0f, e - 15) : std::ldexp(m / 1024.0f, -14);
    return h & 0x8000 ? -v : v;
}

void gpuhair_print(const char* when, uint32_t pass, const GpuHairSample& s) noexcept
{
    PSP_DEBUG("gpu hair %s: pass %u obj %llx %.2f m; step clock %.6f cpu %.6f stored %.6f used "
             "%.6f; shared %02X obj %02X %02X %02X; flags %02X %02X %02X %02X -> %02X %02X %02X "
             "%02X; rounds %u",
             when, pass, static_cast<unsigned long long>(s.object), s.distance, s.clock_dt,
             s.cpu_dt, s.stored_dt, s.used_dt, s.shared, s.object_flags[0], s.object_flags[1],
             s.object_214, s.before[0], s.before[1], s.before[2], s.before[3], s.after[0],
             s.after[1], s.after[2], s.after[3], s.rounds);
}

void gpuhair_detour(uint64_t object, uint64_t record)
{
    GpuHairSample s;
    float at[3]{};
    const bool have = object && record && core::guarded_copy(at, record + 0x20, sizeof at) &&
                      core::guarded_copy(s.before, record + 0xE8, sizeof s.before);
    if (have)
        s.distance = std::sqrt(at[0] * at[0] + at[1] * at[1] + at[2] * at[2]);
    g_gpuhair_orig(object, record);
    const bool released = g_release.load(std::memory_order_acquire);
    if (released)
        g_gpuhair_calls.fetch_add(1, std::memory_order_relaxed);
    if (!have || !(s.distance < kGpuHairNear))
        return;
    s.object = object;
    std::memcpy(s.at, at, sizeof s.at);
    if (released) {
        AcquireSRWLockExclusive(&g_head_lock);
        if (g_head_object == object) {
            std::memcpy(g_head_at, at, sizeof g_head_at);
            g_head_have = true;
        }
        ReleaseSRWLockExclusive(&g_head_lock);
    }
    s.clock_dt = read_f32(core::image().base + 0x0ABB'EF4C);
    s.used_dt = read_f32(record + 0x64);
    core::guarded_copy(s.after, record + 0xE8, sizeof s.after);
    core::guarded_copy(&s.rounds, record + 0xE5, 1);
    core::guarded_copy(s.object_flags, object + 0x20C, sizeof s.object_flags);
    core::guarded_copy(&s.object_214, object + 0x214, 1);
    if (released && (s.object_flags[0] & 1) && !g_ride_object.load(std::memory_order_relaxed)) {
        AcquireSRWLockShared(&g_head_lock);
        const float d[3] = {at[0] - g_head_at[0], at[1] - g_head_at[1], at[2] - g_head_at[2]};
        const bool near_head = g_head_have && d[0] * d[0] + d[1] * d[1] + d[2] * d[2] < 0.25f;
        ReleaseSRWLockShared(&g_head_lock);
        if (near_head)
            g_ride_object.store(object, std::memory_order_relaxed);
    }
    uint16_t half = 0;
    if (core::guarded_copy(&half, object + 0x3C, sizeof half))
        s.stored_dt = half_to_float(half);
    // What the job above hands over: its step (+0x8C) and the fresh / valid bits (+0xC0).
    uint64_t shared = 0;
    if (core::guarded_copy(&shared, object + 0x158, sizeof shared) && shared) {
        core::guarded_copy(&s.shared, shared + 0xC0, 1);
        if (core::guarded_copy(&half, shared + 0x8C, sizeof half))
            s.cpu_dt = half_to_float(half);
    }
    if (!released) {
        if (!TryAcquireSRWLockExclusive(&g_gpuhair_lock))
            return;
        int slot = 0;
        for (int i = 0; i < 4; ++i) {
            if (g_gpuhair_held[i].object == object) {
                slot = i;
                break;
            }
            if (g_gpuhair_held_ms[i] < g_gpuhair_held_ms[slot])
                slot = i;
        }
        g_gpuhair_held[slot] = s;
        g_gpuhair_held_ms[slot] = GetTickCount64();
        ReleaseSRWLockExclusive(&g_gpuhair_lock);
        return;
    }
    g_gpuhair_near.fetch_add(1, std::memory_order_relaxed);
    if (s.after[3] & 8)
        g_gpuhair_step.fetch_add(1, std::memory_order_relaxed);
    if (s.after[0] & 1)
        g_gpuhair_solve.fetch_add(1, std::memory_order_relaxed);
    uint32_t top = g_gpuhair_rounds.load(std::memory_order_relaxed);
    while (s.rounds > top && !g_gpuhair_rounds.compare_exchange_weak(top, s.rounds)) {
    }
    const uint32_t pass = g_released_passes.load(std::memory_order_relaxed);
    if ((pass <= 6 || pass % 8 == 0) &&
        g_gpuhair_lines.fetch_add(1, std::memory_order_relaxed) < kGpuHairLines)
        gpuhair_print("in the exposure", pass, s);
}

void gpuhair_reset() noexcept
{
    g_gpuhair_calls.store(0, std::memory_order_relaxed);
    g_gpuhair_near.store(0, std::memory_order_relaxed);
    g_gpuhair_lines.store(0, std::memory_order_relaxed);
    g_gpuhair_step.store(0, std::memory_order_relaxed);
    g_gpuhair_solve.store(0, std::memory_order_relaxed);
    g_gpuhair_rounds.store(0, std::memory_order_relaxed);
    GpuHairSample held[4];
    ULONGLONG held_ms[4]{};
    AcquireSRWLockExclusive(&g_gpuhair_lock);
    for (int i = 0; i < 4; ++i) {
        held[i] = g_gpuhair_held[i];
        held_ms[i] = g_gpuhair_held_ms[i];
    }
    ReleaseSRWLockExclusive(&g_gpuhair_lock);
    const ULONGLONG now = GetTickCount64();
    const GpuHairSample* nearest = nullptr;
    for (int i = 0; i < 4; ++i)
        if (held[i].object && now - held_ms[i] < 1000) {
            gpuhair_print("while held", 0, held[i]);
            if (!nearest || held[i].distance < nearest->distance)
                nearest = &held[i];
        }
    AcquireSRWLockExclusive(&g_head_lock);
    g_head_object = nearest ? nearest->object : 0;
    g_head_have = nearest != nullptr;
    if (nearest)
        std::memcpy(g_head_at, nearest->at, sizeof g_head_at);
    ReleaseSRWLockExclusive(&g_head_lock);
}

void gpuhair_summary() noexcept
{
    PSP_DEBUG("gpu hair: %u set-ups, %u within %.0f m (%u with the step pass, %u with the solver, "
             "most rounds %u; hook %s)",
             g_gpuhair_calls.load(std::memory_order_relaxed),
             g_gpuhair_near.load(std::memory_order_relaxed), kGpuHairNear,
             g_gpuhair_step.load(std::memory_order_relaxed),
             g_gpuhair_solve.load(std::memory_order_relaxed),
             g_gpuhair_rounds.load(std::memory_order_relaxed), g_gpuhair_orig ? "on" : "OFF");
}

// Keeps the graphics card's hair stage off for frozen hair. 0x2BD3820(object, ...) decides
// for each instance and frame whether it is stepped. With no new frame from the hair job
// (shared+0xC0 bit 0x40, shared = *(object+0x158)) it still steps the hair with the last step
// the job left (half float, shared+0x8C), unless that step is under 0.0001 or the game is
// paused (0x2BD3B68..0x2BD3BA6). Frozen hair brings no new frame, so from the first released
// pass each pass repeated the last step from before the pause: 0.0354 s for a pass of 0.0083
// (0.4.21). The call is shown another step instead and the old value goes back afterwards:
//   zero       the same way out as a pause. The hair keeps its shape, but it does not follow
//              the head when that moves (0.4.23). After the exposure.
//   real       on foot: the time and movement since the last step. Held hair came off the head
//              there, a little more with every photo (0.4.47). See foot_next.
//   its own    a whole frame the job made in normal play: `vehicle_hair_sync` in a vehicle. One
//              such step (about 0.038 s) covers several passes. Until 0.4.42 it ran whole in one
//              of them, and the hair stood still in the others: six separate copies of it in a
//              photo of 1/4 s. Now each pass gets its own part of the frame. See tape_next.
// A frame of the job also carries the motion since the last one (3x4 matrix, shared+0x50) and the
// wind (shared+0x90, half floats). The strands hold the speed of the road themselves and the
// motion takes it off again: 1.21 m in a step of 0.038 s at 32 m/s (log of 0.4.27). So step and
// motion belong together. What went wrong before:
//   the slice, with how far the body moved in the pass     blown straight back (0.4.24)
//   0.0002 s, with the same                                torn apart (0.4.25)
//   the slice, no motion, without and with the wind        thrown forward (0.4.26, 0.4.27)
//   the last frame before photo mode, repeated             pulled into a straight line (0.4.28)
// What they share is the seat behind the head, not the step or the wind: see hair_shapes_travel.
// Bit 0x80 of the flags marks the frame's motion as unused. Without it the call takes how far the
// whole instance moved in this pass instead (0x2BD39A9), so the bit is set again for the call.
// Only with freeze_all_hair: nothing here ties an instance to its owner. 14 functions share
// the first 26 bytes, and the whole signature is longer than the loader takes for one hook
// (0.4.22 was refused for that), so hairupdate_install compares all of it first.
constexpr uint32_t kHairUpdateRva = 0x02BD'3820;
constexpr uint8_t kHairUpdateBytes[] = {
    0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0x90,
    0x00, 0x00, 0x00, 0xC5, 0x78, 0x29, 0x84, 0x24, 0x80, 0x00, 0x00, 0x00, 0xC5, 0xF8,
    0x29, 0x7C, 0x24, 0x70, 0xC5, 0xF8, 0x29, 0x74, 0x24, 0x60, 0x4C, 0x89, 0xC7, 0x49};
using HairUpdateFn = uint64_t(uint64_t, uint64_t, uint64_t, uint64_t);
HairUpdateFn* g_hairupdate_orig = nullptr;
std::atomic<uint32_t> g_hairupdate_calls{0}, g_hairupdate_zeroed{0}, g_hairupdate_fresh{0}, g_hairupdate_failed{0};
std::atomic<int> g_vehicle_hair_sync{1};
constexpr uint32_t kFrameMotion = 0x50;
std::atomic<uint32_t> g_ride_lines{0}, g_ride_calls{0};

// The three bytes that also keep the stage off (0x2BD3B84..0x2BD3BA6).
uint32_t hair_gate_bytes() noexcept
{
    uint8_t b[3]{};
    const uintptr_t base = core::image().base;
    core::guarded_copy(&b[0], base + 0x0ABB'E2E0, 1);
    core::guarded_copy(&b[1], base + 0x0744'6278, 1);
    core::guarded_copy(&b[2], base + 0x0ABB'E2E1, 1);
    return b[0] | (uint32_t{b[1]} << 8) | (uint32_t{b[2]} << 16);
}

// For one stepped hair piece on the subject's head: the frame that is used once more. "frame" is
// its motion over its step, "body" how fast the body moves now; they should be close.
void ride_log(uint64_t object, uint64_t inst, uint8_t flags, const float (&motion)[12],
              const uint8_t (&wind)[12], float slice, float step) noexcept
{
    if (g_ride_object.load(std::memory_order_relaxed) != object ||
        g_ride_lines.fetch_add(1, std::memory_order_relaxed) >= 70)
        return;
    float now[3]{}, before[3]{};
    core::guarded_copy(now, inst + 0xA0, sizeof now);
    core::guarded_copy(before, inst + 0xE0, sizeof before);
    const float d[3] = {now[0] - before[0], now[1] - before[1], now[2] - before[2]};
    uint16_t w[6]{};
    std::memcpy(w, wind, sizeof w);
    PSP_DEBUG("hair ride: pass %u step %.6f obj %llx flags %02X gate %06X; body %.2f m/s, frame "
             "%.2f m/s (%.4f %.4f %.4f m), wind %.3f %.3f %.3f, push %.3f %.3f %.3f",
             g_released_passes.load(std::memory_order_relaxed), step,
             static_cast<unsigned long long>(object), flags, hair_gate_bytes(),
             slice > 0.0f ? std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]) / slice : 0.0f,
             step > 0.0f ? std::sqrt(motion[3] * motion[3] + motion[7] * motion[7] +
                                     motion[11] * motion[11]) / step
                         : 0.0f,
             motion[3], motion[7], motion[11], half_to_float(w[0]), half_to_float(w[2]),
             half_to_float(w[4]), half_to_float(w[1]), half_to_float(w[3]), half_to_float(w[5]));
}

// --- the frames of normal play, kept to be used again in an exposure ----------------------
// One frame of the job over and over pulled the hair into a straight line (0.4.28). So the last
// frames each hair piece really got while driving are kept, 0x50 bytes from shared+0x50, and an
// exposure plays them: from the newest back and forth, so nothing jumps where it starts.
constexpr uint32_t kFrameBytes = 0x50, kTapeFrames = 24, kTapes = 256, kTapeProbe = 8;
constexpr size_t kAtStep = 0x3C, kAtCounter = 0x3E, kAtWind = 0x40; // in the 0x50 bytes
struct HairFrame {
    uint8_t data[kFrameBytes];
    float moved[3]; // the whole instance, since the last frame
    float shapes[2]; // least and most movement listed for the first solid shapes
    float head[3]; // seen from the seat
    bool head_ok;
    ULONGLONG ms;
    uint8_t flags;
    bool held; // came while the stage was kept off (photo mode, pause)
};
struct HairTape {
    std::atomic<uint64_t> object{0};
    std::atomic<ULONGLONG> ms{0};
    uint32_t count = 0; // frames ever kept
    HairFrame frames[kTapeFrames]{};
    uint32_t held_count = 0; // these are not played, only the newest is kept for the log
    HairFrame held{};
    // The exposure that plays it:
    uint32_t shot = 0, pass = 0, played = 0, usable = 0;
    bool logged = false;
    float debt = 0.0f; // world time not yet given to the hair
    float into = 0.0f; // seconds of the frame being played that the hair has had
    bool whole = false; // plays whole frames, as 0.4.42 did
    bool spaced = false; // keeps further off the solid shapes for now
    uint32_t spacing = 0; // what it had
    Sway sway; // of the head in the exposure
    float sway_step = 0.0f;
    uint8_t order[kTapeFrames]{};
};
HairTape g_tapes[kTapes];
std::atomic<uint32_t> g_tape_shot{0};
std::atomic<float> g_exposure_s{0.0f};
// Shorter steps than this drift away from what the game's own steps give, so in a very fine
// exposure the hair moves in every second or third pass instead.
constexpr float kPartLeast = 0.0039f;
std::atomic<uint32_t> g_part_steps{0}, g_whole_steps{0}, g_part_bad{0};

float frame_step(const HairFrame& f) noexcept
{
    uint16_t h = 0;
    std::memcpy(&h, f.data + kAtStep, sizeof h);
    return half_to_float(h);
}

// Each object is updated by one worker at a time, so only the claim of a place is contended.
HairTape* hair_tape(uint64_t object, bool claim) noexcept
{
    const auto at = static_cast<uint32_t>((object >> 3) * 0x9E3779B1u >> 7);
    const ULONGLONG now = GetTickCount64();
    for (uint32_t i = 0; i < kTapeProbe; ++i)
        if (g_tapes[(at + i) % kTapes].object.load(std::memory_order_acquire) == object)
            return &g_tapes[(at + i) % kTapes];
    if (!claim)
        return nullptr;
    for (uint32_t i = 0; i < kTapeProbe; ++i) {
        HairTape& t = g_tapes[(at + i) % kTapes];
        uint64_t was = t.object.load(std::memory_order_relaxed);
        if ((!was || now - t.ms.load(std::memory_order_relaxed) > 10000) &&
            t.object.compare_exchange_strong(was, object, std::memory_order_acq_rel)) {
            t.count = t.held_count = 0;
            t.spaced = false;
            t.shot = 0;
            t.ms.store(now, std::memory_order_relaxed);
            return &t;
        }
    }
    return nullptr;
}

// The list of solid shapes for the character's hair in this frame, put in the frame's upload memory
// by the draw (0x3B0DB4): offset at instance+0x24, count at instance+0x28. In photo mode the car's
// seat and headrest are listed as standing still (their start place equals their place) while the
// hair is told it moved by a metre or more, and the character's own shapes keep the last frame
// from before photo mode. The strands were swept through the headrest from behind and came out
// straight, whatever the step, movement and wind were (0.4.24 to 0.4.31). So every shape gets the
// start place that goes with the movement this hair step is given.
constexpr uint32_t kUploadBaseRva = 0x075D'F140; // u64
constexpr uint32_t kShapesMax = 255;
constexpr uint32_t kPlacesMax = 128; // 79 for the player
std::atomic<uint32_t> g_shape_calls{0}, g_shape_refused{0}, g_shape_lines{0};

SRWLOCK g_shape_lock = SRWLOCK_INIT; // several hair pieces can share one list

// 0.4.40 to 0.4.43 made the head itself wider for the hair. All pieces share its shapes, so the
// braids were lifted off the scalp. Now the loose pieces keep further off instead (object+0xA0, see
// hair_spacing_widen), from their first step in an exposure until the first call after it.
constexpr uint32_t kSpacing = 0xA0;
std::atomic<uint32_t> g_spaced{0}, g_spacing_back{0};

uint32_t hair_shapes(uint64_t inst, HairShape* out, uint32_t most, uintptr_t& at) noexcept
{
    uint32_t offset = 0;
    uint16_t count = 0;
    uint64_t base = 0;
    if (!core::guarded_copy(&offset, inst + 0x24, sizeof offset) ||
        !core::guarded_copy(&count, inst + 0x28, sizeof count) || offset == 0xFFFF'FFFFu ||
        !count || count > kShapesMax ||
        !core::guarded_copy(&base, core::image().base + kUploadBaseRva, sizeof base) || !base)
        return 0;
    at = base + offset;
    const uint32_t n = std::min<uint32_t>(count, most);
    if (!core::guarded_copy(out, at, n * sizeof(HairShape)))
        return 0;
    for (uint32_t i = 0; i < n; ++i)
        if (!hair_shape_ok(out[i]))
            return 0;
    return n;
}

// The job marks a frame it wrote with 0x80 alone (0x51EE350). 0.4.29 waited for 0x40, which
// normal play never sets, and kept nothing. Pieces that are not stepped need no tape.
void tape_keep(uint64_t object, uint64_t inst) noexcept
{
    uint8_t stepped = 0;
    if (!core::guarded_copy(&stepped, object + 0x20C, 1) || !(stepped & 1))
        return;
    uint64_t shared = 0;
    HairFrame f{};
    if (!core::guarded_copy(&shared, object + 0x158, sizeof shared) || !shared ||
        !core::guarded_copy(&f.flags, shared + 0xC0, 1) ||
        !core::guarded_copy(f.data, shared + kFrameMotion, sizeof f.data))
        return;
    HairTape* t = hair_tape(object, true);
    if (!t)
        return;
    float now[3]{}, before[3]{};
    core::guarded_copy(now, inst + 0xA0, sizeof now);
    core::guarded_copy(before, inst + 0xE0, sizeof before);
    for (int i = 0; i < 3; ++i)
        f.moved[i] = now[i] - before[i];
    HairShape shapes[kShapesMax];
    uintptr_t at = 0;
    const uint32_t all = hair_shapes(inst, shapes, kShapesMax, at);
    f.head_ok = head_from_seat(shapes, all, f.head);
    const uint32_t n = std::min(all, 8u); // the car's own come first
    f.shapes[0] = n ? 1e9f : 0.0f;
    for (uint32_t i = 0; i < n; ++i) {
        f.shapes[0] = std::min(f.shapes[0], hair_shape_moved(shapes[i]));
        f.shapes[1] = std::max(f.shapes[1], hair_shape_moved(shapes[i]));
    }
    f.ms = GetTickCount64();
    f.held = hair_gate_bytes() != 0;
    if (f.held && !(f.flags & 0x80))
        return; // no new one, just photo mode waiting
    if (f.held) { // photo mode can bring any number of these before the shutter
        t->held = f;
        ++t->held_count;
    } else {
        t->frames[t->count % kTapeFrames] = f;
        ++t->count;
    }
    t->ms.store(f.ms, std::memory_order_relaxed);
}

void tape_log(const HairTape& t) noexcept
{
    const uint32_t n = std::min(t.count, kTapeFrames);
    PSP_DEBUG("hair tape: obj %llx, %u frames kept, %u usable, %u while held",
             static_cast<unsigned long long>(t.object.load(std::memory_order_relaxed)), n, t.usable,
             t.held_count);
    // Oldest first, 0 = the newest, then the newest one that came while held.
    for (uint32_t line = 0; line < n + (t.held_count ? 1u : 0u); ++line) {
        const uint32_t i = line < n ? n - 1 - line : 0;
        const HairFrame& f = line < n ? t.frames[(t.count - 1 - i) % kTapeFrames] : t.held;
        float m[12];
        uint16_t w[6], c = 0, g[6];
        std::memcpy(m, f.data, sizeof m);
        std::memcpy(g, f.data + 0x30, sizeof g);
        std::memcpy(w, f.data + kAtWind, sizeof w);
        std::memcpy(&c, f.data + kAtCounter, sizeof c);
        const float s = frame_step(f);
        const float moved = std::sqrt(f.moved[0] * f.moved[0] + f.moved[1] * f.moved[1] +
                                      f.moved[2] * f.moved[2]);
        PSP_DEBUG("hair tape -%u: %s flags %02X step %.6f n %u; motion %.4f %.4f %.4f m, body "
                 "%.4f m, shapes %.4f to %.4f m; wind %.3f %.3f %.3f, push %.3f %.3f %.3f; a %.3f "
                 "%.3f %.3f b %.3f %.3f %.3f",
                 i, f.held ? "held" : "live", f.flags, s, c, m[3], m[7], m[11], moved, f.shapes[0], f.shapes[1],
                 half_to_float(w[0]), half_to_float(w[2]), half_to_float(w[4]), half_to_float(w[1]),
                 half_to_float(w[3]), half_to_float(w[5]), half_to_float(g[0]), half_to_float(g[2]),
                 half_to_float(g[4]), half_to_float(g[1]), half_to_float(g[3]), half_to_float(g[5]));
    }
}

// Writes the frame to show in this pass; false when the hair waits. A second frame drawn in the
// same pass waits too.
bool tape_next(HairTape& t, uint32_t pass, float slice, uint8_t (&out)[kFrameBytes]) noexcept
{
    const uint32_t shot = g_tape_shot.load(std::memory_order_relaxed);
    if (t.shot != shot) {
        t.shot = shot;
        t.logged = false;
        t.pass = ~0u;
        t.played = t.usable = 0;
        t.debt = t.into = 0.0f;
        t.sway = {};
        t.sway_step = 0.0f;
        ULONGLONG newest = 0;
        const uint32_t n = std::min(t.count, kTapeFrames);
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t k = (t.count - 1 - i) % kTapeFrames;
            const HairFrame& f = t.frames[k];
            const float s = frame_step(f);
            if (!(f.flags & 0x80) || !(s >= 0.001f && s <= 0.1f))
                continue;
            if (!newest)
                newest = f.ms;
            if (newest - f.ms <= 2000)
                t.order[t.usable++] = static_cast<uint8_t>(k);
        }
        t.whole = t.usable && g_exposure_s.load(std::memory_order_relaxed) <
                                  frame_step(t.frames[t.order[0]]);
    }
    if (!t.usable || t.pass == pass)
        return false;
    t.pass = pass;
    t.debt += slice;
    t.sway_step += slice;
    const uint32_t round = t.usable > 1 ? 2 * t.usable - 2 : 1;
    const uint32_t k = t.played % round;
    const HairFrame& f = t.frames[t.order[k < t.usable ? k : round - k]];
    const float s = frame_step(f);
    std::memcpy(out, f.data, sizeof out);
    if (!t.whole) {
        if (t.debt < kPartLeast && t.debt < s)
            return false;
        const float step = std::min(t.debt, s);
        if (hair_frame_part(out, step / s, step)) {
            t.debt -= step;
            t.into += step;
            if (t.into >= s) {
                t.into -= s;
                ++t.played;
            }
            g_part_steps.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        t.whole = true; // not a frame that can be cut: whole ones for the rest of the exposure
        g_part_bad.fetch_add(1, std::memory_order_relaxed);
    }
    if (t.debt < s)
        return false;
    t.debt -= s;
    ++t.played;
    g_whole_steps.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void hair_shapes_travel(HairTape& tape, uint64_t object, uint64_t inst, const uint8_t (&data)[kFrameBytes]) noexcept
{
    HairShape shapes[kShapesMax];
    uintptr_t at = 0;
    AcquireSRWLockExclusive(&g_shape_lock);
    struct Unlock {
        ~Unlock() { ReleaseSRWLockExclusive(&g_shape_lock); }
    } unlock;
    const uint32_t n = hair_shapes(inst, shapes, kShapesMax, at);
    if (!n) {
        g_shape_refused.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    float head[3];
    if (head_from_seat(shapes, n, head)) {
        tape.sway.add(head, tape.sway_step);
        tape.sway_step = 0.0f;
    }
    float m[12]{};
    std::memcpy(m, data, sizeof m);
    float least = 1e9f, most = 0.0f;
    for (uint32_t i = 0; i < n; ++i) {
        const float d = hair_shape_moved(shapes[i]);
        least = std::min(least, d);
        most = std::max(most, d);
        hair_shape_travel(shapes[i], m);
    }
    const bool ok = core::guarded_store(at, shapes, n * sizeof(HairShape));
    (ok ? g_shape_calls : g_shape_refused).fetch_add(1, std::memory_order_relaxed);
    if (g_shape_lines.fetch_add(1, std::memory_order_relaxed) < 20)
        PSP_DEBUG("hair shapes: obj %llx, %u, listed as moved %.4f to %.4f m, hair moved %.4f m%s",
                 static_cast<unsigned long long>(object), n, least, most, std::sqrt(m[3] * m[3] + m[7] * m[7] + m[11] * m[11]),
                 ok ? "" : ", NOT written");
}

void spacing_widen(HairTape& t, uint64_t object) noexcept
{
    uint32_t word = 0;
    if (t.spaced || !core::guarded_copy(&word, object + kSpacing, sizeof word))
        return;
    const uint32_t was = word;
    if (hair_spacing_widen(word) && core::guarded_store(object + kSpacing, &word, sizeof word)) {
        t.spacing = was;
        t.spaced = true;
        g_spaced.fetch_add(1, std::memory_order_relaxed);
    }
}

void spacing_restore(uint64_t object) noexcept
{
    HairTape* t = hair_tape(object, false);
    if (!t || !t->spaced)
        return;
    t->spaced = false;
    uint32_t word = 0, wide = t->spacing;
    hair_spacing_widen(wide);
    if (core::guarded_copy(&word, object + kSpacing, sizeof word) && word == wide &&
        core::guarded_store(object + kSpacing, &t->spacing, sizeof t->spacing) &&
        g_spacing_back.fetch_add(1, std::memory_order_relaxed) == 0)
        PSP_DEBUG("hair spacing: put back after the exposure");
}

// --- hair on foot -------------------------------------------------------------------------
// The character moves in an exposure (it breathes, shifts its weight, walks), also with its pose
// frozen. So each hair piece is stepped by the time that passed, with how far the character went
// (instance: axes and place now at +0x70, before at +0xB0) and with the solid shapes starting where
// they were at the last step. What is left of the time waits for the next step, also over
// several photos, until photo mode is left.
struct FootHair {
    std::atomic<uint64_t> object{0};
    std::atomic<ULONGLONG> ms{0};
    uint32_t session = 0, shot = 0, pass = 0, count = 0;
    float debt = 0.0f, clock = 0.0f;
    float motion[12]{};
    struct Place {
        float at[3], turn[4];
    } places[kPlacesMax]{};
};
FootHair g_foot[kTapes];
std::atomic<uint32_t> g_foot_steps{0}, g_foot_lost{0}, g_foot_refused{0}, g_foot_lines{0};

FootHair* foot_hair(uint64_t object) noexcept
{
    const auto at = static_cast<uint32_t>((object >> 3) * 0x9E3779B1u >> 7);
    const ULONGLONG now = GetTickCount64();
    for (uint32_t i = 0; i < kTapeProbe; ++i)
        if (FootHair& f = g_foot[(at + i) % kTapes]; f.object.load(std::memory_order_acquire) == object) {
            f.ms.store(now, std::memory_order_relaxed);
            return &f;
        }
    for (uint32_t i = 0; i < kTapeProbe; ++i) {
        FootHair& f = g_foot[(at + i) % kTapes];
        uint64_t was = f.object.load(std::memory_order_relaxed);
        if ((!was || now - f.ms.load(std::memory_order_relaxed) > 10000) &&
            f.object.compare_exchange_strong(was, object, std::memory_order_acq_rel)) {
            f.session = 0;
            f.ms.store(now, std::memory_order_relaxed);
            return &f;
        }
    }
    return nullptr;
}

// Writes the frame for this pass and the start places of the shapes; false when the hair waits.
bool foot_next(uint64_t object, uint64_t inst, uint32_t pass, float slice,
               uint8_t (&out)[kFrameBytes]) noexcept
{
    uint8_t stepped = 0;
    if (!inst || !core::guarded_copy(&stepped, object + 0x20C, 1) || !(stepped & 1))
        return false;
    FootHair* f = foot_hair(object);
    if (!f)
        return false;
    const uint32_t shot = g_tape_shot.load(std::memory_order_relaxed);
    const uint32_t session = g_keep_session.load(std::memory_order_relaxed);
    const bool fresh = f->session != session;
    if (!fresh && f->shot == shot && f->pass == pass)
        return false; // a second frame drawn in the same pass
    f->shot = shot;
    f->pass = pass;
    HairShape shapes[kShapesMax];
    uintptr_t at = 0;
    AcquireSRWLockExclusive(&g_shape_lock);
    struct Unlock {
        ~Unlock() { ReleaseSRWLockExclusive(&g_shape_lock); }
    } unlock;
    const auto forget = [&] {
        f->debt = 0.0f;
        for (int i = 0; i < 12; ++i)
            f->motion[i] = i % 5 == 0 ? 1.0f : 0.0f;
    };
    const auto keep_places = [&](uint32_t n) {
        f->count = n;
        for (uint32_t i = 0; i < n && i < kPlacesMax; ++i) {
            std::memcpy(f->places[i].at, shapes[i].at, sizeof f->places[i].at);
            std::memcpy(f->places[i].turn, shapes[i].turn, sizeof f->places[i].turn);
        }
    };
    if (fresh) {
        forget();
        f->clock = 0.0f;
        f->session = session;
        f->count = 0;
    }
    float now[16]{}, before[16]{}, moved[12]{};
    if (!core::guarded_copy(now, inst + 0x70, sizeof now) ||
        !core::guarded_copy(before, inst + 0xB0, sizeof before) || !hair_motion(now, before, moved)) {
        // Held for this pass, and what came before it is not made up for later.
        forget();
        f->count = 0;
        g_foot_lost.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    hair_motion_add(f->motion, moved);
    f->debt += slice;
    f->clock += slice;
    if (f->count && f->debt < kPartLeast)
        return false;
    uint32_t n = hair_shapes(inst, shapes, kShapesMax, at);
    if (!n || n > kPlacesMax) {
        g_foot_refused.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (f->count != n) { // the first pass, or another list: from here on
        keep_places(n);
        forget();
        return false;
    }
    float most = 0.0f, own = 0.0f;
    HairShape listed[kShapesMax];
    std::memcpy(listed, shapes, n * sizeof(HairShape));
    for (uint32_t i = 0; i < n; ++i) {
        const auto& p = f->places[i];
        hair_shape_from(shapes[i], p.at, p.turn, f->motion);
        const float d[3] = {shapes[i].at[0] - p.at[0], shapes[i].at[1] - p.at[1],
                            shapes[i].at[2] - p.at[2]};
        own = std::max(own, std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]));
        most = std::max(most, hair_shape_moved(listed[i]));
    }
    if (own > 0.5f) { // another list with the same number of shapes
        keep_places(n);
        forget();
        g_foot_lost.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (!core::guarded_store(at, shapes, n * sizeof(HairShape))) {
        g_foot_refused.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    keep_places(n);
    std::memcpy(out, f->motion, sizeof f->motion);
    const uint16_t h = hair_half(std::min(f->debt, 0.05f));
    std::memcpy(out + kAtStep, &h, sizeof h);
    uint16_t c = 0; // 500 a second, on from the last frame of normal play
    std::memcpy(&c, out + kAtCounter, sizeof c);
    c = static_cast<uint16_t>(c + static_cast<uint32_t>(f->clock * 500.0f));
    std::memcpy(out + kAtCounter, &c, sizeof c);
    if (g_foot_lines.fetch_add(1, std::memory_order_relaxed) < 30 ||
        (core::trace_on() && g_ride_object.load(std::memory_order_relaxed) == object))
        PSP_DEBUG("hair on foot: pass %u obj %llx step %.6f, character moved %.4f %.4f %.4f m; %u "
                  "shapes, up to %.4f m on the character, listed as %.4f",
                  pass, static_cast<unsigned long long>(object), f->debt, f->motion[3],
                  f->motion[7], f->motion[11], n, own, most);
    g_foot_steps.fetch_add(1, std::memory_order_relaxed);
    forget();
    return true;
}

uint64_t hairupdate_detour(uint64_t object, uint64_t a2, uint64_t a3, uint64_t a4)
{
    const bool released = g_release.load(std::memory_order_acquire);
    const float slice = g_slice.load(std::memory_order_relaxed);
    if (object && !released)
        spacing_restore(object);
    if (object && a3 && !released && g_vehicle_hair_sync.load(std::memory_order_relaxed) &&
        follow_in_vehicle())
        tape_keep(object, a3);
    if (!object || !g_freeze_all.load(std::memory_order_relaxed) ||
        (released ? !(slice > 0.0f) : !hair_kept_after_shot()))
        return g_hairupdate_orig(object, a2, a3, a4);
    (released ? g_hairupdate_calls : g_keep_calls).fetch_add(1, std::memory_order_relaxed);
    uint64_t shared = 0;
    uint8_t flags = 0;
    uint8_t frame[kFrameBytes]{}; // the job's own, put back afterwards
    uint8_t shown[kFrameBytes]{};
    bool changed = false;
    if (core::guarded_copy(&shared, object + 0x158, sizeof shared) && shared &&
        core::guarded_copy(&flags, shared + 0xC0, 1) &&
        core::guarded_copy(frame, shared + kFrameMotion, sizeof frame)) {
        std::memcpy(shown, frame, sizeof shown);
        const uint32_t pass = g_released_passes.load(std::memory_order_relaxed);
        const bool sync = released && g_vehicle_hair_sync.load(std::memory_order_relaxed);
        const bool driving = follow_in_vehicle();
        HairTape* tape = sync && driving ? hair_tape(object, false) : nullptr;
        uint8_t part[kFrameBytes];
        bool walk = false;
        const bool play = tape && !(flags & 0x40) && tape_next(*tape, pass, slice, part);
        if (play) {
            spacing_widen(*tape, object);
            tape->ms.store(GetTickCount64(), std::memory_order_relaxed); // keeps its place
            // Its counter (500 a second) goes on from the last one instead of back.
            uint16_t c = 0;
            std::memcpy(&c, frame + kAtCounter, sizeof c);
            std::memcpy(shown, part, sizeof shown);
            c = static_cast<uint16_t>(c + static_cast<uint32_t>(static_cast<float>(pass) * slice * 500.0f));
            std::memcpy(shown + kAtCounter, &c, sizeof c);
        } else if (sync && !driving && !(flags & 0x40) && foot_next(object, a3, pass, slice, shown)) {
            walk = true;
        } else {
            const uint16_t zero = 0;
            std::memcpy(shown + kAtStep, &zero, sizeof zero);
        }
        if (flags & 0x40) {
            (released ? g_hairupdate_fresh : g_keep_fresh).fetch_add(1, std::memory_order_relaxed);
        } else {
            changed = core::guarded_store(shared + kFrameMotion, shown, sizeof shown);
            if (play) {
                if (changed)
                    hair_shapes_travel(*tape, object, a3, shown);
                const uint8_t with = flags | 0x80; // the call takes the bit out again
                if (core::guarded_store(shared + 0xC0, &with, 1))
                    g_ride_calls.fetch_add(1, std::memory_order_relaxed);
                float motion[12]{};
                uint8_t wind[12]{};
                std::memcpy(motion, shown, sizeof motion);
                std::memcpy(wind, shown + kAtWind, sizeof wind);
                if (!tape->logged && g_ride_object.load(std::memory_order_relaxed) == object) {
                    tape->logged = true;
                    tape_log(*tape);
                }
                uint16_t used = 0;
                std::memcpy(&used, shown + kAtStep, sizeof used);
                ride_log(object, a3, flags, motion, wind, slice, half_to_float(used));
            } else if (walk) {
                const uint8_t with = flags | 0x80; // the movement in the frame counts
                core::guarded_store(shared + 0xC0, &with, 1);
            } else if (released) {
                g_hairupdate_zeroed.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    const uint64_t result = g_hairupdate_orig(object, a2, a3, a4);
    if (changed) {
        uint8_t now[kFrameBytes]{}; // a frame the hair job wrote meanwhile stays
        if (!core::guarded_copy(now, shared + kFrameMotion, sizeof now) ||
            (std::memcmp(now, shown, sizeof now) == 0 &&
             !core::guarded_store(shared + kFrameMotion, frame, sizeof frame)))
            g_hairupdate_failed.fetch_add(1, std::memory_order_relaxed);
    }
    return result;
}

void hairupdate_install() noexcept
{
    uint8_t have[sizeof kHairUpdateBytes]{};
    if (!core::guarded_copy(have, core::image().base + kHairUpdateRva, sizeof have) ||
        std::memcmp(have, kHairUpdateBytes, sizeof have) != 0) {
        PSP_WARN("hook 'gpu hair update' not installed (the function's bytes differ)");
        return;
    }
    constexpr size_t kLen = std::min<size_t>(sizeof kHairUpdateBytes, VISE_HOOK_MAX_EXPECTED_BYTES);
    core::hook("gpu hair update", kHairUpdateRva, &hairupdate_detour, &g_hairupdate_orig,
               std::span<const uint8_t>(kHairUpdateBytes).first(kLen));
}

void hairupdate_reset() noexcept
{
    g_ride_lines.store(0, std::memory_order_relaxed);
    g_tape_shot.fetch_add(1, std::memory_order_relaxed);
    g_ride_object.store(0, std::memory_order_relaxed);
    g_ride_calls.store(0, std::memory_order_relaxed);
    g_shape_calls.store(0, std::memory_order_relaxed);
    g_shape_refused.store(0, std::memory_order_relaxed);
    g_shape_lines.store(0, std::memory_order_relaxed);
    g_part_steps.store(0, std::memory_order_relaxed);
    g_whole_steps.store(0, std::memory_order_relaxed);
    g_part_bad.store(0, std::memory_order_relaxed);
    g_foot_steps.store(0, std::memory_order_relaxed);
    g_foot_lost.store(0, std::memory_order_relaxed);
    g_foot_refused.store(0, std::memory_order_relaxed);
    g_foot_lines.store(0, std::memory_order_relaxed);
    g_spaced.store(0, std::memory_order_relaxed);
    g_spacing_back.store(0, std::memory_order_relaxed);
    PSP_DEBUG("hair gate: %06X at the shutter (three bytes, any set keeps hair off)", hair_gate_bytes());
    g_hairupdate_calls.store(0, std::memory_order_relaxed);
    g_hairupdate_zeroed.store(0, std::memory_order_relaxed);
    g_hairupdate_fresh.store(0, std::memory_order_relaxed);
    g_hairupdate_failed.store(0, std::memory_order_relaxed);
}

void hairupdate_summary() noexcept
{
    if (g_vehicle_hair_sync.load(std::memory_order_relaxed) && follow_in_vehicle() &&
        !g_real_time.load(std::memory_order_relaxed) && !g_ride_calls.load(std::memory_order_relaxed)) {
        const uint64_t object = g_ride_object.load(std::memory_order_relaxed);
        const HairTape* t = object ? hair_tape(object, false) : nullptr;
        PSP_WARN("hair tape: nothing was played, the hair was held (piece %llx, %s)",
                 static_cast<unsigned long long>(object), t ? "has a tape" : "no tape");
        if (t)
            tape_log(*t);
    }
    if (!follow_in_vehicle())
        PSP_DEBUG("hair on foot: %u steps, %u passes with no usable movement, %u with no usable shapes",
                 g_foot_steps.load(std::memory_order_relaxed),
                 g_foot_lost.load(std::memory_order_relaxed),
                 g_foot_refused.load(std::memory_order_relaxed));
    PSP_DEBUG("hair shapes: set in %u hair steps, refused in %u",
             g_shape_calls.load(std::memory_order_relaxed),
             g_shape_refused.load(std::memory_order_relaxed));
    PSP_DEBUG("hair steps: %u parts of a frame, %u whole frames%s",
             g_part_steps.load(std::memory_order_relaxed),
             g_whole_steps.load(std::memory_order_relaxed),
             g_part_bad.load(std::memory_order_relaxed)
                 ? "; a frame could not be cut, so hair went on in whole ones"
                 : "");
    // The strands themselves are only on the graphics card, so how deep one is cannot be said.
    // Tells the head's own movement in normal driving from one the exposure would add.
    if (const uint64_t object = g_ride_object.load(std::memory_order_relaxed))
        if (const HairTape* t = hair_tape(object, false); t && t->sway.n > 1 && t->usable > 1) {
            Sway live;
            for (uint32_t i = t->usable; i-- > 0;) // oldest first
                if (const HairFrame& f = t->frames[t->order[i]]; f.head_ok)
                    live.add(f.head, frame_step(f));
            const auto rate = [](const Sway& s) { return s.seconds > 0.0f ? s.way / s.seconds : 0.0f; };
            PSP_DEBUG("head in the seat: driving, last %.2f s: %.1f cm away, %.2f m/s, at most %.2f; "
                     "exposure, %.2f s: %.1f cm away, %.2f m/s, at most %.2f",
                     live.seconds, live.moved() * 100.0f, rate(live), live.fastest,
                     t->sway.seconds, t->sway.moved() * 100.0f, rate(t->sway), t->sway.fastest);
        }
    PSP_DEBUG("hair spacing: %u loose hair pieces kept %.0f mm off the head and other solid shapes",
             g_spaced.load(std::memory_order_relaxed), kHairSpacing * 100.0f / 255.0f);
    PSP_DEBUG("gpu hair freeze: %u calls, zero step in %u, a kept frame in %u, a new frame "
             "in %u, %u not put back; vehicle_hair_sync %d, hook %s",
             g_hairupdate_calls.load(std::memory_order_relaxed),
             g_hairupdate_zeroed.load(std::memory_order_relaxed),
             g_ride_calls.load(std::memory_order_relaxed),
             g_hairupdate_fresh.load(std::memory_order_relaxed),
             g_hairupdate_failed.load(std::memory_order_relaxed),
             g_vehicle_hair_sync.load(std::memory_order_relaxed), g_hairupdate_orig ? "on" : "OFF");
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
    PSP_DEBUG("time: frame clamp %s, regime %c, floor %.6f s (A %.6f, B %.6f), hair_dt %d",
             frame_clamp().ok ? "found" : "NOT found (raw formula)", regime ? 'B' : 'A', floor,
             read_f32(frame_clamp().floor_a), read_f32(frame_clamp().floor_b),
             g_hair_mode.load(std::memory_order_relaxed));
}

void hair_summary() noexcept
{
    PSP_DEBUG("hair: %u steps, %u set to the world step, context dt %.6f..%.6f s",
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
// kicked forward on every uneven step. The clock step (clock, raw dt, scale, clamp)
// with clamp 0 advances by exactly raw x scale, so during engine-timed passes the gameplay
// clock and the second scaled clock get (slice, 1.0, 0): every pass is exactly one slice.
// The first passes ramp from the last running frame time down to the slice, so the change
// of step is gradual (it falls in the settle run). With hair and cloth frozen
// there is no settle run to hide the ramp in, so the first
// pass is one slice already (timeflow_hair_motion). Real-time clocks are left alone (10a).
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
// --- cutscenes follow the exposure's clock -------------------------------------------------
// A cutscene does not run on the gameplay clock: its step function takes the time from the
// cutscene's own soundtrack, and that plays in real time during released passes, so a 4 ms
// exposure held five seconds of acting. The step function already has the other route, used
// when a scene is played slower or faster than normal: it silences the soundtrack and steps
// by the gameplay clock, and once the rate is normal again the soundtrack picks up from the
// scene's own time. So during released passes a scene at normal rate is stepped with its rate
// a hair off 1, for that call only, and the gameplay clock (one exact slice a pass) drives it.
// A scene that copies its time from another one is left alone; the other one is stepped here.
constexpr uint32_t kSceneStepRva = 0x0023'DB00; // (scene, float* step out, float* time in/out)
constexpr uint8_t kSceneStepBytes[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56, 0x57, 0x53, 0x48,
                                       0x83, 0xEC, 0x48, 0xC5, 0xF8, 0x29, 0x74, 0x24, 0x30};
constexpr uint32_t kSceneFlags = 0x48;   // u32, bit 13: soundtrack silenced for an odd rate
constexpr uint32_t kSceneId = 0x60;      // u32
constexpr uint32_t kSceneParent = 0x454; // u32, not 0: time is copied from that scene
constexpr uint32_t kSceneRates = 0x470;  // f32[2]; the soundtrack is used when their product is 1
constexpr float kSceneRateNudge = 0.9999f;
using SceneStepFn = void(uintptr_t scene, float* step, float* time);
SceneStepFn* g_scene_step_orig = nullptr;
// For the log: the first scene stepped this way in the exposure.
std::atomic<uintptr_t> g_scene_first{0};
std::atomic<uint32_t> g_scene_id{0}, g_scene_steps{0}, g_scene_flags{0};
std::atomic<int64_t> g_scene_ns{0};

void scene_step_detour(uintptr_t scene, float* step, float* time)
{
    float rates[2] = {};
    uint32_t parent = 0;
    if (!g_release.load(std::memory_order_acquire) ||
        g_real_time.load(std::memory_order_relaxed) || !scene || !step || !time ||
        !core::guarded_copy(rates, scene + kSceneRates, sizeof rates) ||
        !core::guarded_copy(&parent, scene + kSceneParent, sizeof parent) || parent ||
        rates[0] * rates[1] != 1.0f) {
        g_scene_step_orig(scene, step, time);
        return;
    }
    const float nudged = rates[0] * kSceneRateNudge;
    core::guarded_store(scene + kSceneRates, &nudged, sizeof nudged);
    g_scene_step_orig(scene, step, time);
    float now = 0.0f;
    if (core::guarded_copy(&now, scene + kSceneRates, sizeof now) && now == nudged)
        core::guarded_store(scene + kSceneRates, &rates[0], sizeof rates[0]);

    uintptr_t first = 0;
    if (g_scene_first.compare_exchange_strong(first, scene, std::memory_order_relaxed)) {
        first = scene;
        uint32_t id = 0;
        core::guarded_copy(&id, scene + kSceneId, sizeof id);
        g_scene_id.store(id, std::memory_order_relaxed);
    }
    if (first == scene) {
        uint32_t flags = 0;
        core::guarded_copy(&flags, scene + kSceneFlags, sizeof flags);
        g_scene_flags.store(flags, std::memory_order_relaxed);
        g_scene_steps.fetch_add(1, std::memory_order_relaxed);
        g_scene_ns.fetch_add(static_cast<int64_t>(static_cast<double>(*step) * 1e9),
                             std::memory_order_relaxed);
    }
}

void scene_reset() noexcept
{
    g_scene_first.store(0, std::memory_order_relaxed);
    g_scene_id.store(0, std::memory_order_relaxed);
    g_scene_steps.store(0, std::memory_order_relaxed);
    g_scene_flags.store(0, std::memory_order_relaxed);
    g_scene_ns.store(0, std::memory_order_relaxed);
}

void scene_summary() noexcept
{
    if (!g_scene_step_orig) {
        PSP_WARN("cutscene: step hook is off; a cutscene keeps its own time in long exposures");
        return;
    }
    const uint32_t steps = g_scene_steps.load(std::memory_order_relaxed);
    if (!steps)
        return;
    PSP_DEBUG("cutscene: scene %X ran %.4f s in %u steps on the world's clock (soundtrack %s)",
             g_scene_id.load(std::memory_order_relaxed),
             static_cast<double>(g_scene_ns.load(std::memory_order_relaxed)) * 1e-9, steps,
             (g_scene_flags.load(std::memory_order_relaxed) & 0x2000u) ? "silenced" : "not linked");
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
constexpr int kControls = 6;
constexpr uint64_t kControlKeys[kControls] = {0xEA0151DC00000000ull, 0x0E83633C00000000ull,
                                      0x74D5E09100000000ull, 0x281E61A500000000ull,
                                      0xFDFFBE3000000000ull, 0xCF46BC1A00000000ull};
constexpr const char* kControlNames[kControls] = {"throttle",  "brake", "steering",
                                                  "handbrake", "yaw",   "second steering"};
constexpr int kSteering = 2;
std::atomic<int> g_hold_controls{1};
std::atomic<uint64_t> g_ctrl_value[kControls]{};
std::atomic<bool> g_ctrl_have[kControls]{};
// Opening photo mode cuts the pad a few frames before the camera goes live, so the last
// write before photo mode is already zero (2026-12-23 log: throttle 0 at release in a car and
// a boat, and the driver lunged as on letting off). The last non-zero value of each control
// is kept too, and used when it came within kCtrlRecentMs of the final write.
std::atomic<uint64_t> g_ctrl_nonzero[kControls]{};
std::atomic<ULONGLONG> g_ctrl_nonzero_ms[kControls]{};
std::atomic<ULONGLONG> g_ctrl_last_ms[kControls]{};
constexpr ULONGLONG kCtrlRecentMs = 1000;
std::atomic<uint64_t> g_ctrl_obj{0};
std::atomic<uint32_t> g_ctrl_held{0};

// --- the steering the physics gets (0.4.49) ----------------------------------------------
// In two 0.4.47 shots of a car doing donuts the front wheels were drawn both turned and
// straight. The steering property above was held at full lock all along, but the game keeps
// a second value beside it: what the player asks for on the stick, at +0xD4 of the car's
// steering part. 0x381B130 reads it from the pad each step, so with the pad cut it is zero.
// 0x5047DB0 packs both for the physics (+0x20 the steering, +0x24 the stick, +0x28 the second
// steering, +0x2C the steering with its sign turned). The pack is noted while driving, and
// during the exposure every pack and the part's own value are given the noted ones.
constexpr uint8_t kSteerPackBytes[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56,
                                       0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x58, 0xC5, 0xF8,
                                       0x29, 0x74, 0x24, 0x40};
constexpr uint8_t kSteerPartBytes[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57,
                                       0x55, 0x53, 0x48, 0x81, 0xEC, 0x88, 0x01, 0x00, 0x00};
constexpr uint32_t kPackSteer = 0x20, kPartStick = 0xD4;
using SteerPackFn = uint64_t(uint64_t vehicle, uint64_t ctrl, uint64_t wheels, uint64_t a4,
                             uint32_t a5, uint8_t* pack);
using SteerPartFn = uint64_t(uint64_t part, uint64_t pad, uint64_t a3, uint64_t a4);
SteerPackFn* g_steerpack_orig = nullptr;
SteerPartFn* g_steerpart_orig = nullptr;
struct SteerPack {
    float steer = 0.0f, stick = 0.0f, second = 0.0f, turned = 0.0f;
};
static_assert(sizeof(SteerPack) == 16);
// The stick is cut a few frames before the camera goes live; a longer gap is the player
// letting go of it.
constexpr ULONGLONG kStickCutMs = 300;
std::mutex g_steer_mutex;
SteerPack g_steer_last, g_steer_turning;
uint64_t g_steer_obj = 0;                    // the car the two packs above belong to; 0: none
uint64_t g_steer_prop = 0;                   // the steering property beside g_steer_turning
ULONGLONG g_steer_last_ms = 0, g_steer_turning_ms = 0;
std::atomic<uint32_t> g_steer_packs{0}, g_steer_changed{0}, g_steer_parts{0};
SteerPack g_steer_lo, g_steer_hi;            // what the game had, over one exposure

// The pack to hold for this car; false when none was noted. Call with the mutex held.
bool steer_hold_locked(uint64_t ctrl, SteerPack* out, bool* from_before) noexcept
{
    if (!g_steer_obj || g_steer_obj != ctrl)
        return false;
    *from_before = std::fabs(g_steer_last.stick) <= 0.01f && g_steer_turning_ms != 0 &&
                   g_steer_last_ms - g_steer_turning_ms <= kStickCutMs;
    *out = *from_before ? g_steer_turning : g_steer_last;
    return true;
}

bool control_nonzero(uint64_t v) noexcept
{
    float lo = 0.0f, hi = 0.0f;
    std::memcpy(&lo, &v, 4);
    std::memcpy(&hi, reinterpret_cast<const char*>(&v) + 4, 4);
    return std::fabs(lo) > 0.01f || std::fabs(hi) > 0.01f;
}

// The value held during the exposure: the last write, unless that was a cut to zero right
// after a non-zero value.
uint64_t control_hold_value(int i, bool* from_before = nullptr) noexcept
{
    if (i == kSteering) {
        // The wheels turn back over a few frames after the cut, so the last value can be part
        // of the way there: the one from the last frame with the stick over is used.
        std::lock_guard<std::mutex> lk(g_steer_mutex);
        SteerPack hold;
        bool cut = false;
        if (steer_hold_locked(g_ctrl_obj.load(std::memory_order_relaxed), &hold, &cut) && cut) {
            if (from_before)
                *from_before = true;
            return g_steer_prop;
        }
    }
    const uint64_t last = g_ctrl_value[i].load(std::memory_order_relaxed);
    const ULONGLONG nz_ms = g_ctrl_nonzero_ms[i].load(std::memory_order_relaxed);
    const bool use_nz = !control_nonzero(last) && nz_ms != 0 &&
                        g_ctrl_last_ms[i].load(std::memory_order_relaxed) - nz_ms <= kCtrlRecentMs;
    if (from_before)
        *from_before = use_nz;
    return use_nz ? g_ctrl_nonzero[i].load(std::memory_order_relaxed) : last;
}

int control_index(uint64_t key) noexcept
{
    for (int i = 0; i < kControls; ++i)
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
                    (g_slice.load(std::memory_order_relaxed) > 0.0f ||
                     g_real_time.load(std::memory_order_relaxed)) &&
                    g_ctrl_have[i].load(std::memory_order_relaxed) &&
                    g_ctrl_obj.load(std::memory_order_relaxed) == ctrl) {
                    uint64_t held = control_hold_value(i);
                    g_ctrl_held.fetch_add(1, std::memory_order_relaxed);
                    return g_propset_orig(ctrl, key, &held, a4, a5);
                }
            } else if (!photo_camera_live()) {
                uint64_t v = 0;
                if (core::guarded_copy(&v, reinterpret_cast<uintptr_t>(value), sizeof v)) {
                    if (g_ctrl_obj.exchange(ctrl, std::memory_order_relaxed) != ctrl)
                        for (int k = 0; k < kControls; ++k) {
                            g_ctrl_have[k].store(false, std::memory_order_relaxed);
                            g_ctrl_nonzero_ms[k].store(0, std::memory_order_relaxed);
                        }
                    const ULONGLONG now = GetTickCount64();
                    if (control_nonzero(v)) {
                        g_ctrl_nonzero[i].store(v, std::memory_order_relaxed);
                        g_ctrl_nonzero_ms[i].store(now, std::memory_order_relaxed);
                    }
                    g_ctrl_last_ms[i].store(now, std::memory_order_relaxed);
                    g_ctrl_value[i].store(v, std::memory_order_relaxed);
                    g_ctrl_have[i].store(true, std::memory_order_relaxed);
                }
            }
        }
    }
    return g_propset_orig(ctrl, key, value, a4, a5);
}

bool controls_holding() noexcept
{
    return g_release.load(std::memory_order_acquire) &&
           g_hold_controls.load(std::memory_order_relaxed) &&
           (g_slice.load(std::memory_order_relaxed) > 0.0f ||
            g_real_time.load(std::memory_order_relaxed));
}

uint64_t steerpack_detour(uint64_t vehicle, uint64_t ctrl, uint64_t wheels, uint64_t a4, uint32_t a5,
                          uint8_t* pack)
{
    const uint64_t result = g_steerpack_orig(vehicle, ctrl, wheels, a4, a5, pack);
    if (!ctrl || !pack || ctrl != follow_vehicle_ctrl())
        return result;
    const bool holding = controls_holding();
    if (!holding && (g_release.load(std::memory_order_relaxed) || photo_camera_live()))
        return result;
    SteerPack game, hold;
    std::memcpy(&game, pack + kPackSteer, sizeof game);
    if (!holding) {
        const ULONGLONG now = GetTickCount64();
        std::lock_guard<std::mutex> lk(g_steer_mutex);
        if (g_steer_obj != ctrl) {
            g_steer_obj = ctrl;
            g_steer_turning_ms = 0;
        }
        g_steer_last = game;
        g_steer_last_ms = now;
        if (std::fabs(game.stick) > 0.01f && g_ctrl_have[kSteering].load(std::memory_order_relaxed) &&
            g_ctrl_obj.load(std::memory_order_relaxed) == ctrl) {
            g_steer_turning = game;
            g_steer_turning_ms = now;
            g_steer_prop = g_ctrl_value[kSteering].load(std::memory_order_relaxed);
        }
        return result;
    }
    bool cut = false;
    uint32_t n = 0;
    {
        std::lock_guard<std::mutex> lk(g_steer_mutex);
        if (!steer_hold_locked(ctrl, &hold, &cut))
            return result;
        n = g_steer_packs.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n == 1) {
            g_steer_lo = g_steer_hi = game;
        } else {
            g_steer_lo.steer = (std::min)(g_steer_lo.steer, game.steer);
            g_steer_hi.steer = (std::max)(g_steer_hi.steer, game.steer);
            g_steer_lo.stick = (std::min)(g_steer_lo.stick, game.stick);
            g_steer_hi.stick = (std::max)(g_steer_hi.stick, game.stick);
        }
    }
    const bool differs = std::fabs(game.steer - hold.steer) > 0.02f ||
                         std::fabs(game.stick - hold.stick) > 0.02f ||
                         std::fabs(game.second - hold.second) > 0.02f;
    if (differs)
        g_steer_changed.fetch_add(1, std::memory_order_relaxed);
    std::memcpy(pack + kPackSteer, &hold, sizeof hold);
    core::log_some(n <= 8, "steering: pass %u step %u: the game had wheels %.3f stick %.3f second %.3f; "
                   "given %.3f %.3f %.3f%s",
                   g_released_passes.load(std::memory_order_relaxed), n, game.steer, game.stick,
                   game.second, hold.steer, hold.stick, hold.second, cut ? " (from before the cut)" : "");
    return result;
}

uint64_t steerpart_detour(uint64_t part, uint64_t pad, uint64_t a3, uint64_t a4)
{
    const uint64_t result = g_steerpart_orig(part, pad, a3, a4);
    if (!controls_holding())
        return result;
    uint64_t ctrl = 0;
    if (!core::guarded_copy(&ctrl, static_cast<uintptr_t>(part) + 8, sizeof ctrl) || !ctrl ||
        ctrl != follow_vehicle_ctrl())
        return result;
    SteerPack hold;
    bool cut = false;
    {
        std::lock_guard<std::mutex> lk(g_steer_mutex);
        if (!steer_hold_locked(ctrl, &hold, &cut))
            return result;
    }
    if (core::guarded_store(static_cast<uintptr_t>(part) + kPartStick, &hold.stick, sizeof hold.stick))
        g_steer_parts.fetch_add(1, std::memory_order_relaxed);
    return result;
}

void steer_summary() noexcept
{
    const uint32_t n = g_steer_packs.load(std::memory_order_relaxed);
    if (!n)
        return;
    std::lock_guard<std::mutex> lk(g_steer_mutex);
    PSP_DEBUG("steering: %u physics steps, %u of them corrected (stick held %u times); the game had wheels "
             "%.3f to %.3f, stick %.3f to %.3f",
             n, g_steer_changed.load(std::memory_order_relaxed),
             g_steer_parts.load(std::memory_order_relaxed), g_steer_lo.steer, g_steer_hi.steer,
             g_steer_lo.stick, g_steer_hi.stick);
}

// --- the gear, and what the body does (0.4.25) ------------------------------------------
// In a 0.4.24 shot the driver's upper body lunged forward while the car went from 4th to 5th.
// The gearbox decides on a shift in 0x519AED0, inside the lowest and highest gear allowed
// (+0xDC, +0xD8; the game's own setter is 0x24E58A0). With `hold_vehicle_controls` both are
// set to the gear at the shutter for the exposure and put back afterwards.
constexpr uint32_t kGearNow = 0xC4, kGearNext = 0xCC, kGearCount = 0xD4, kGearHighest = 0xD8,
                   kGearLowest = 0xDC, kGearStepless = 0xF5;
std::mutex g_gear_mutex;
uintptr_t g_gear_box = 0;
int32_t g_gear_held = 0, g_gear_highest = 0, g_gear_lowest = 0;
double g_body_pos[3]{};
bool g_body_have = false;
double g_body_last_ns = 0.0;

void gear_release_hold() noexcept
{
    std::lock_guard<std::mutex> lk(g_gear_mutex);
    if (!g_gear_box)
        return;
    int32_t high = 0, low = 0, now = 0;
    const bool read = core::guarded_copy(&high, g_gear_box + kGearHighest, 4) &&
                      core::guarded_copy(&low, g_gear_box + kGearLowest, 4) &&
                      core::guarded_copy(&now, g_gear_box + kGearNow, 4);
    // Only our own values are taken out again.
    bool back = read;
    if (read && high == g_gear_held)
        back = core::guarded_store(g_gear_box + kGearHighest, &g_gear_highest, 4) && back;
    if (read && low == g_gear_held)
        back = core::guarded_store(g_gear_box + kGearLowest, &g_gear_lowest, 4) && back;
    PSP_DEBUG("gear: limits %s (%d to %d), in gear %d", back ? "put back" : "NOT put back",
             g_gear_lowest, g_gear_highest, now);
    g_gear_box = 0;
}

void gear_hold() noexcept
{
    gear_release_hold();
    g_body_have = false;
    g_body_last_ns = 0.0;
    const uintptr_t box = follow_vehicle_gearbox();
    int32_t now = 0, next = 0, count = 0, high = 0, low = 0;
    uint8_t stepless = 0;
    if (!box || !core::guarded_copy(&now, box + kGearNow, 4) ||
        !core::guarded_copy(&next, box + kGearNext, 4) ||
        !core::guarded_copy(&count, box + kGearCount, 4) ||
        !core::guarded_copy(&high, box + kGearHighest, 4) ||
        !core::guarded_copy(&low, box + kGearLowest, 4) ||
        !core::guarded_copy(&stepless, box + kGearStepless, 1))
        return;
    const bool sane = count >= 2 && count <= 16 && now >= 0 && now < count && next >= 0 &&
                      next < count && low >= 0 && low <= high && high < count;
    // A shift already under way is left to finish.
    const bool hold = sane && !stepless && g_hold_controls.load(std::memory_order_relaxed);
    PSP_DEBUG("gear: at the shutter %d, next %d, of %d, limits %d to %d%s -> %s", now, next, count,
             low, high, stepless ? ", stepless" : "",
             hold ? "held" : !sane ? "not held (unexpected values)" : "not held");
    if (!hold)
        return;
    std::lock_guard<std::mutex> lk(g_gear_mutex);
    g_gear_box = box;
    g_gear_held = next;
    g_gear_highest = high;
    g_gear_lowest = low;
    core::guarded_store(box + kGearHighest, &next, 4);
    core::guarded_store(box + kGearLowest, &next, 4);
}

// Once per released pass, before it runs: where the last one left the car and the head.
void body_log_pass() noexcept
{
    const uint32_t pass = g_released_passes.load(std::memory_order_relaxed);
    if (!core::log_debug() || (pass > 80 && !core::trace_on()) || !follow_in_vehicle())
        return;
    FollowPose p;
    if (!follow_read(p))
        return;
    const double ns = static_cast<double>(g_game_ns.load(std::memory_order_relaxed));
    double speed = 0.0;
    if (g_body_have && ns > g_body_last_ns) {
        const double d[3] = {p.pos[0] - g_body_pos[0], p.pos[1] - g_body_pos[1],
                             p.pos[2] - g_body_pos[2]};
        speed = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]) / ((ns - g_body_last_ns) * 1e-9);
    }
    std::memcpy(g_body_pos, p.pos, sizeof g_body_pos);
    g_body_have = true;
    g_body_last_ns = ns;
    float at[3]{};
    AcquireSRWLockShared(&g_head_lock);
    const bool head = g_head_have;
    std::memcpy(at, g_head_at, sizeof at);
    ReleaseSRWLockShared(&g_head_lock);
    const auto along = [&](const double (&axis)[3]) {
        return at[0] * axis[0] + at[1] * axis[1] + at[2] * axis[2];
    };
    int32_t now = -1, next = -1;
    uint8_t slipping = 0;
    float clutch = 0.0f;
    if (const uintptr_t box = follow_vehicle_gearbox()) {
        core::guarded_copy(&now, box + kGearNow, 4);
        core::guarded_copy(&next, box + kGearNext, 4);
        core::guarded_copy(&slipping, box + 0x6C, 1);
        clutch = read_f32(box + 0x58);
    }
    // The camera rides with the car, so in the car's axes the head stays put unless it moves.
    core::log_some(pass <= 80, "body: pass %u gear %d next %d clutch %.2f%s; %.2f m/s; head right %.4f forward %.4f "
             "up %.4f%s",
             pass, now, next, clutch, slipping ? " slipping" : "", speed,
             p.rotation ? along(p.right) : at[0], p.rotation ? along(p.fwd) : at[1],
             p.rotation ? along(p.up) : at[2],
             !head ? " (no head)" : p.rotation ? "" : " (world axes)");
}

void controls_report(const char* when) noexcept
{
    char line[512];
    int n = std::snprintf(line, sizeof line, "controls %s: obj %llx", when,
                          static_cast<unsigned long long>(g_ctrl_obj.load()));
    for (int i = 0; i < kControls && n > 0 && n < static_cast<int>(sizeof line); ++i) {
        bool before = false;
        const uint64_t v = control_hold_value(i, &before);
        float lo = 0.0f, hi = 0.0f;
        std::memcpy(&lo, &v, 4);
        std::memcpy(&hi, reinterpret_cast<const char*>(&v) + 4, 4);
        n += std::snprintf(line + n, sizeof line - n, ", %s %s%016llx (%.3f|%.3f)%s",
                           kControlNames[i], g_ctrl_have[i].load() ? "" : "none ",
                           static_cast<unsigned long long>(v), lo, hi,
                           before ? " from before the cut" : "");
    }
    PSP_DEBUG("%s", line);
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
    PSP_DEBUG("pose: anim rate %s for ped id %08X (%u slot call(s))",
             req == 0 ? "frozen at 0.0" : "restored to 1.0", id, n);
}
} // namespace

void timeflow_set_vehicle_hair_sync(int on) noexcept
{
    g_vehicle_hair_sync.store(on, std::memory_order_relaxed);
}

void timeflow_set_freeze_all(int on) noexcept
{
    g_freeze_all.store(on, std::memory_order_relaxed);
}

HairMotion timeflow_hair_motion() noexcept
{
    if (!g_secmotion_orig || g_real_time.load(std::memory_order_relaxed))
        return HairMotion::Loose;
    // Without the submit hook the job runs with an old step, so the hair is not frozen.
    return g_secsubmit_orig && g_freeze_all.load(std::memory_order_relaxed) ? HairMotion::Frozen
                                                                            : HairMotion::Loose;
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
    core::hook("secondary motion submit", 0x048B'64A0, &secsubmit_detour, &g_secsubmit_orig,
               std::span<const uint8_t>(kSecSubmitBytes));
    hairupdate_install();
    core::hook("gpu hair set-up (log)", kGpuHairRva, &gpuhair_detour, &g_gpuhair_orig,
               std::span<const uint8_t>(kGpuHairBytes));
    core::hook("game time channel advance", 0x0222'6040, &advance_detour, &g_advance_orig,
               std::span<const uint8_t>(kAdvanceBytes));
    core::hook("cutscene step", kSceneStepRva, &scene_step_detour, &g_scene_step_orig,
               std::span<const uint8_t>(kSceneStepBytes));
    core::hook("vehicle property set", 0x0529'9CA0, &propset_detour, &g_propset_orig,
               std::span<const uint8_t>(kPropSetBytes));
    core::hook("vehicle steering pack", 0x0504'7DB0, &steerpack_detour, &g_steerpack_orig,
               std::span<const uint8_t>(kSteerPackBytes));
    core::hook("vehicle steering part", 0x0381'B130, &steerpart_detour, &g_steerpart_orig,
               std::span<const uint8_t>(kSteerPartBytes));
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
    if (!core::log_debug())
        return;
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
        PSP_DEBUG("%s", line);
    }
}

void timeflow_dump_lanes(const char* when) noexcept
{
    if (!core::log_debug())
        return;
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
        PSP_DEBUG("lanes %s: lane%u slots 0x%llX ring 0x%llX count %u top %u cost %u levels%s",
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
            PSP_DEBUG("lanes %s: lane%u slot%u flag %u event 0x%llX thread %lu raw %llX %llX %llX "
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
        PSP_DEBUG("lanes %s: pool 0x%llX entries 0x%llX stride %u cap %u", when,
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
                PSP_DEBUG("lanes %s: slot%u raw: fn 0x%llX level %u refs %u flags %u body 0x%llX",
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
                PSP_DEBUG("lanes %s: pool slot %u fn 0x%llX level %u retry %u cost %u refs %u "
                         "tags 0x%llX",
                         when, s, static_cast<unsigned long long>(fn), lvl, retry, costb, refs,
                         static_cast<unsigned long long>(tags));
                ++shown;
            }
            if (!shown)
                PSP_DEBUG("lanes %s: pool has no live slots", when);
        }
    }
}

void timeflow_dump_all_threads() noexcept
{
    if (!core::log_debug())
        return;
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
    gear_release_hold();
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
        PSP_DEBUG("pose: anim rate restore at unload (id %08X, %u slot call(s))", frozen, sent);
    }
    restore_held(resolved());
}

void timeflow_set_real_time(bool on) noexcept
{
    g_real_time.store(on, std::memory_order_relaxed);
}

bool timeflow_real_time() noexcept { return g_real_time.load(std::memory_order_relaxed); }

void timeflow_set_exposure(float seconds) noexcept
{
    g_exposure_s.store(seconds, std::memory_order_relaxed);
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
    PSP_DEBUG("look: completed a %u-tick grade fade before the first pass", dur);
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
        g_early_regs.store(0, std::memory_order_relaxed);
        g_early_inside.store(0, std::memory_order_relaxed);
        g_early_rescues.store(0, std::memory_order_relaxed);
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
        g_shot_id.fetch_add(1, std::memory_order_relaxed);
        hair_reset();
        gpuhair_reset();
        hairupdate_reset();
        scene_reset();
        {
            // Last running frame time (the clock keeps its last dt while photo mode holds).
            const float last = read_f32(core::image().base + kGameplayClockRva + 0x0C);
            const bool ramp =
                timeflow_hair_motion() == HairMotion::Loose && last > 0.0f && last < kFrameCap;
            g_ramp_from.store(ramp ? last : 0.0f,
                              std::memory_order_relaxed);
            g_exact_steps.store(0, std::memory_order_relaxed);
            g_frozen_steps.store(0, std::memory_order_relaxed);
            g_zero_submits.store(0, std::memory_order_relaxed);
        g_pose_calls.store(0, std::memory_order_relaxed);
            g_ctrl_held.store(0, std::memory_order_relaxed);
            g_steer_packs.store(0, std::memory_order_relaxed);
            g_steer_changed.store(0, std::memory_order_relaxed);
            g_steer_parts.store(0, std::memory_order_relaxed);
            controls_report("at release");
        }
        trace_summary("at release");
        if (kStallWatch)
            watch_arm();
        gear_hold();
        g_keep_jobs.store(0, std::memory_order_relaxed);
        g_keep_calls.store(0, std::memory_order_relaxed);
        g_keep_fresh.store(0, std::memory_order_relaxed);
        // Before the release, so nothing gets through between its end and the check for it.
        g_hair_keep.store(timeflow_hair_motion() == HairMotion::Frozen, std::memory_order_release);
        g_release.store(true, std::memory_order_release);
    } else {
        g_release.store(false, std::memory_order_release);
        gear_release_hold();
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
        gpuhair_summary();
        hairupdate_summary();
        scene_summary();
        steer_summary();
        PSP_DEBUG("time: %u exact world steps (hook %s), ramp from %.6f s",
                 g_exact_steps.load(std::memory_order_relaxed),
                 g_advance_orig ? "on" : "OFF", g_ramp_from.load(std::memory_order_relaxed));
        PSP_DEBUG("freeze: %u secondary-motion steps skipped, %u submits queued with a zero step "
                 "(hook %s; all %d, player %d); controls: %u writes held (hold %d, hook %s, car ctrl %llx)",
                 g_frozen_steps.load(std::memory_order_relaxed),
                 g_zero_submits.load(std::memory_order_relaxed),
                 g_secsubmit_orig ? "on" : "OFF", g_freeze_all.load(),
                 g_freeze_hair.load(), g_ctrl_held.load(std::memory_order_relaxed),
                 g_hold_controls.load(), g_propset_orig ? "on" : "OFF",
                 static_cast<unsigned long long>(follow_vehicle_ctrl()));
        PSP_DEBUG("pose: %u anim-rate slot call(s) this shot (%s)", g_pose_calls.load(),
                 g_set_anim_rate ? "bound" : "not bound");
        PSP_INFO("time: world ran for %u passes, %.3f s of game time",
                 g_released_passes.load(std::memory_order_relaxed), timeflow_game_seconds());
        g_real_time.store(false, std::memory_order_relaxed);
    }
}

void timeflow_stall_rescue(bool after_shot) noexcept
{
    if (!kBarrierRelease || (!after_shot && !g_release.load(std::memory_order_acquire)))
        return;
    // The first stall of an exposure waits for the 1 s stall dump, unless a lost completion
    // explains it: then the +3A50 gate alone is released after the short wait, and only when it
    // is short by exactly that one. After the dump every gate gets the short wait, otherwise 40
    // samples at 1.5 s each would run past the capture deadline.
    const ULONGLONG wait = after_shot ? 300
                           : g_wd_logged.load(std::memory_order_relaxed) ? kRescueAgainMs
                                                                         : kRescueAfterMs;
    const ULONGLONG since = timeflow_ms_since_pass();
    if (since < std::min(wait, kRescueAgainMs))
        return;
    const uint32_t pass = g_released_passes.load(std::memory_order_relaxed);
    const bool early = since < wait;
    if (early && (after_shot || !lost_completion(pass)))
        return;
    // Again every kRescueAgainMs while the same pass stays stalled: run 21:09 released #5,
    // then gate +3A50 (#52) came short later in the same pass and the old once-per-pass rule
    // never released it; at 21:05 all three were short at once and the exposure completed.
    // A step already released is skipped below (state/latch), so a repeat cannot release it
    // twice.
    static std::atomic<ULONGLONG> last_try{0};
    const ULONGLONG now_ms = GetTickCount64();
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
            PSP_DEBUG("rescue: stall without a waiting batch (pending %08X, outstanding %u); left alone",
                 pending, outstanding);
        return;
    }
    int released = 0;
    for (int k = 0; k < 3; ++k) {
        const BarrierGate& gate = kGates[k];
        if (early && gate.count_off != 0x3A50)
            continue;
        uint16_t left = 0;
        uint32_t index = 0;
        core::guarded_copy(&left, g + gate.count_off, 2);
        core::guarded_copy(&index, g + gate.index_off, 4);
        if (left == 0 || index >= count || (early && left != 1))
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
                PSP_DEBUG("rescue: gate +%X short by %u but step #%u is state %u latch %u; left alone",
                     gate.count_off, left, index, state, latch);
            continue;
        }
        uint8_t bytes[20]{};
        if (!core::guarded_copy(bytes, base + gate.fn_rva, sizeof bytes) ||
            std::memcmp(bytes, kSlotFnBytes[k], sizeof bytes) != 0) {
            PSP_WARN("rescue: slot fn at 0x%X does not match; not released", gate.fn_rva);
            continue;
        }
        static std::atomic<uint32_t> said{0};
        static std::atomic<ULONGLONG> said_shot{0};
        const ULONGLONG this_shot = g_shot_id.load(std::memory_order_relaxed);
        if (said_shot.exchange(this_shot) != this_shot)
            said.store(0);
        if (said.fetch_add(1) == 0 || core::log_debug())
            PSP_WARN("rescue: world stalled %llu ms; barrier +%X short by %u, releasing step #%u "
                 "(mode %u) through the game's own gate fn 0x%X",
                 static_cast<unsigned long long>(timeflow_ms_since_pass()), gate.count_off, left,
                 index, mode, gate.fn_rva);
        if (gate.count_off == 0x3A50) {
            // Which pass this was, and what was still open: the first three of each shot.
            static std::atomic<uint32_t> lines{0};
            static std::atomic<ULONGLONG> shot{0};
            const ULONGLONG id = g_shot_id.load(std::memory_order_relaxed);
            if (shot.exchange(id) != id)
                lines.store(0);
            if (lines.fetch_add(1) < 3) {
                PSP_DEBUG("rescue: gate +3A50 in pass %u%s", pass,
                         after_shot ? " (after the shot)" : "");
                unfinished_blocks("at the rescue");
            }
        }
        reinterpret_cast<uint8_t (*)()>(base + gate.fn_rva)();
        ++released;
        g_rescues.fetch_add(1, std::memory_order_relaxed);
        if (early)
            g_early_rescues.fetch_add(1, std::memory_order_relaxed);
    }
    static std::atomic<uint32_t> idle_lines{0};
    if (released)
        idle_lines.store(0);
    else if (idle_lines.fetch_add(1) < 3)
        PSP_DEBUG("rescue: stall with no short barrier (outstanding %u); nothing released",
                 outstanding);
}

uint32_t timeflow_rescues() noexcept { return g_rescues.load(std::memory_order_relaxed); }

uint32_t timeflow_block_waits() noexcept { return g_block_waits.load(std::memory_order_relaxed); }

} // namespace game
