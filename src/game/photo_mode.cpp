#include "game/photo_mode.hpp"
#include "game/text_label.hpp"

#include "core/hooks.hpp"
#include "core/image.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"
#include "core/restore.hpp"
#include "game/camera.hpp"
#include "game/fade.hpp"
#include "game/timeflow.hpp"
#include "studio/menu.hpp"
#include "game/ped_probe.hpp"
#include "game/pools.hpp"
#include "game/resolve.hpp"
#include "game/sites.hpp"
#include "game/tele_stream.hpp"
#include "game/unlock.hpp"

#include <windows.h>

#include <atomic>
#include <cstdio>

namespace game {

namespace {

// How long without a camera update before photo mode counts as closed.
constexpr uint64_t kCameraGoneMs = 400;
// How often (frames) the script thread table is walked.
constexpr uint32_t kThreadScanEvery = 15;

// float update(this): the return value is not used by its callers, but is passed through.
using CamUpdateFn = float(void* self);
CamUpdateFn* g_cam_update_orig = nullptr;

std::atomic<uintptr_t> g_cam{0};
std::atomic<uint64_t> g_cam_seen_ms{0};
uintptr_t g_cam_vtable = 0;

// Diagnostics (written by the detour, read by the fiber).
std::atomic<uint64_t> g_cam_calls{0};
std::atomic<uint64_t> g_cam_matched{0};
std::atomic<uintptr_t> g_cam_last_vt{0};

PhotoModeState g_state{};
uint32_t g_frame = 0;

bool find_photo_mode_script() noexcept;
void log_gate_line(const char* tag) noexcept;

// Global pointer to the tree node pool object (05e: g_1498CC210).
constexpr uint32_t kTreePoolRva = 0x098C'C210;

// A world stall during a long exposure (in car: up to ~1 s before the rescue) also pauses the
// camera's update; that is not a new photo-mode session. Treating it as one (2026-12-16
// 22:35) reset the studio/follow camera mid-exposure, and the picture switched to the default
// photo camera halfway through.
bool camera_is_fresh(uint64_t seen, uint64_t now) noexcept
{
    return seen == 0 || (now - seen > kCameraGoneMs && !timeflow_released());
}

// Runs on the game thread that updates the camera. Game script ticks (and so our fiber)
// stop while photo mode holds the world, so this detour is the only code of ours that
// runs during photo mode. Reads memory and logs (the host log is mutex-guarded); it never
// calls natives.
float cam_update_detour(void* self)
{
    bool fresh = false;
    const auto obj = reinterpret_cast<uintptr_t>(self);
    {
        const auto pre_vt = core::read<uintptr_t>(obj);
        if (pre_vt && *pre_vt == g_cam_vtable) {
            const uint64_t seen = g_cam_seen_ms.load(std::memory_order_acquire);
            fresh = camera_is_fresh(seen, GetTickCount64());
            camera_pre_update(obj, fresh);
        }
    }
    const float result = g_cam_update_orig(self);
    g_cam_calls.fetch_add(1, std::memory_order_relaxed);
    const auto vt = core::read<uintptr_t>(obj);
    if (vt)
        g_cam_last_vt.store(*vt, std::memory_order_relaxed);
    if (vt && *vt == g_cam_vtable) {
        g_cam_matched.fetch_add(1, std::memory_order_relaxed);
        const uint64_t now = GetTickCount64();
        g_cam_seen_ms.store(now, std::memory_order_release);
        g_cam.store(obj, std::memory_order_release);
        static uint64_t last_gate_log = 0;
        // Decided once, before the update: both halves must agree on what is a new session.
        if (fresh) {
            PSP_INFO("photo camera running (camera 0x%llX, thread %lu, photo mode script %s)",
                     static_cast<unsigned long long>(obj), GetCurrentThreadId(),
                     find_photo_mode_script() ? "present" : "absent");
            if (core::log_debug())
                log_gate_line("gate at open");
            unlock_report("unlock at open");
            last_gate_log = now;
            // 05f: the photo camera's 16-byte block at +0x6F50 holds the near plane among
            // its four floats; +0x6F14 is a scalar next to it, +0x6F70 the collision byte.
            float block[4] = {};
            float scalar = 0;
            uint8_t hit = 0;
            core::guarded_copy(block, obj + 0x6F50, sizeof block);
            core::guarded_copy(&scalar, obj + 0x6F14, sizeof scalar);
            core::guarded_copy(&hit, obj + 0x6F70, 1);
            PSP_DEBUG("near clip probe: +6F50 = %.4f %.4f %.4f %.4f, +6F14 = %.4f, +6F70 = %u",
                     block[0], block[1], block[2], block[3], scalar, hit);
        } else if (core::log_debug() && now - last_gate_log >= 1000) {
            last_gate_log = now;
            log_gate_line("gate");
            text_label_report();
            fade_report();
            studio::menu_report();
        }
        camera_frame(obj, fresh);
        camera_trace(obj, fresh);
        fade_camera_frame(fresh);
        // Near clip plane (f32 after the FOV; the update writes 0.05 m every frame). A
        // closer plane lets either camera get right up to a face before it cuts in.
        constexpr float kNearClip = 0.01f;
        core::guarded_store(obj + 0x74, &kNearClip, sizeof kNearClip);
        // After the camera's own frame, so a label changed this frame is refreshed now
        // rather than on the next one.
        text_label_camera_frame();
        ped_probe_camera_frame();
        tele_stream_camera_frame(obj, fresh);
    }
    return result;
}

int read_byte(uintptr_t a) noexcept
{
    if (!a)
        return -1;
    const auto v = core::read<uint8_t>(a);
    return v ? *v : -1;
}

// Diagnostic pass, every frame while log_debug(): logs the gate bytes whenever any of them changes, the
// detector's inputs whenever they change, and a heartbeat every 10 s.
void diagnose(uint64_t now, bool camera_live, bool script_seen) noexcept
{
    if (!core::log_debug())
        return;
    const Resolved& r = resolved();
    const int gate[6] = {read_byte(r.held_latch),  read_byte(r.pause_mirror),
                         read_byte(r.pause_bits),  read_byte(r.pause_flag),
                         read_byte(r.pause_latch_set), read_byte(r.pause_latch_clear)};
    static int last_gate[6] = {-2, -2, -2, -2, -2, -2};
    bool gate_changed = false;
    for (int i = 0; i < 6; ++i)
        gate_changed |= gate[i] != last_gate[i];
    if (gate_changed) {
        for (int i = 0; i < 6; ++i)
            last_gate[i] = gate[i];
        PSP_INFO("gate changed: latch=%d mirror=%d bits=%d flag=%d set=%d clear=%d", gate[0],
                 gate[1], gate[2], gate[3], gate[4], gate[5]);
    }

    static bool last_live = false;
    static bool last_script = false;
    if (camera_live != last_live || script_seen != last_script) {
        last_live = camera_live;
        last_script = script_seen;
        PSP_INFO("detector: camera_live=%d photo_script=%d", camera_live, script_seen);
    }

    static uint64_t last_beat = 0;
    static uint64_t last_calls = 0;
    if (now - last_beat >= 10'000) {
        last_beat = now;
        const uint64_t calls = g_cam_calls.load(std::memory_order_relaxed);
        const uintptr_t vt = g_cam_last_vt.load(std::memory_order_relaxed);
        const uintptr_t base = core::image().base;
        PSP_INFO("heartbeat: frame=%u cam_update calls=%llu (+%llu) matched=%llu last_vt=%s0x%llX",
                 g_frame, static_cast<unsigned long long>(calls),
                 static_cast<unsigned long long>(calls - last_calls),
                 static_cast<unsigned long long>(g_cam_matched.load(std::memory_order_relaxed)),
                 vt >= base && vt - base < core::image().size ? "rva " : "",
                 static_cast<unsigned long long>(vt >= base && vt - base < core::image().size
                                                     ? vt - base
                                                     : vt));
        last_calls = calls;
    }
}

bool find_photo_mode_script() noexcept
{
    const Resolved& r = resolved();
    if (!r.thread_array || !r.thread_count)
        return true; // unavailable: do not veto on this signal
    const auto list = core::read<uintptr_t>(r.thread_array);
    const auto count = core::read<uint16_t>(r.thread_count);
    if (!list || !*list || !count)
        return true;
    const uint32_t n = *count < sites::kMaxThreads ? *count : sites::kMaxThreads;
    for (uint32_t i = 0; i < n; ++i) {
        const auto thread = core::read<uintptr_t>(*list + i * sizeof(uintptr_t));
        if (!thread || !*thread)
            continue;
        const auto hash = core::read<uint32_t>(*thread + sites::kThreadScriptHash);
        const auto id = core::read<uint32_t>(*thread + sites::kThreadId);
        if (hash && id && *id != 0 && *hash == sites::kPhotoModeScript)
            return true;
    }
    return false;
}

void emit_state(const vise::Host& host) noexcept
{
    if (!host.has_events())
        return;
    char json[96];
    const int n = std::snprintf(json, sizeof json, "{\"open\":%s,\"world_held\":%s}",
                                g_state.open ? "true" : "false",
                                g_state.world_held ? "true" : "false");
    if (n > 0)
        (void)host.emit_event("photostudio.state", std::string_view(json, static_cast<size_t>(n)));
}

} // namespace

bool read_world_held(bool& held) noexcept
{
    // Mirrors the time module's own advance test (see sites.hpp). The forced-advance
    // term (time-scale lock with a low script channel) is ignored here.
    const Resolved& r = resolved();
    if (!r.held_latch || !r.pause_bits || !r.pause_mirror)
        return false;
    const auto latch = core::read<uint8_t>(r.held_latch);
    const auto bits = core::read<uint8_t>(r.pause_bits);
    const auto mirror = core::read<uint8_t>(r.pause_mirror);
    if (!latch || !bits || !mirror)
        return false;
    held = *latch != 0 || *bits != 0 || *mirror != 0;
    return true;
}

bool photo_mode_install() noexcept
{
    if (!resolved().cam_update)
        return false;
    g_cam_vtable = core::image().at(sites::kCamVtable);
    return core::hook("photo camera update", sites::kCamUpdate.rva, &cam_update_detour,
                      &g_cam_update_orig, sites::kCamUpdate.expected);
}

void photo_mode_tick(const vise::Host& host) noexcept
{
    static bool said_thread = false;
    if (!said_thread) {
        said_thread = true;
        PSP_INFO("script fiber runs on thread %lu", GetCurrentThreadId());
    }
    ++g_frame;
    const uint64_t now = GetTickCount64();
    const uint64_t seen = g_cam_seen_ms.load(std::memory_order_acquire);
    const bool camera_live = seen != 0 && now - seen <= kCameraGoneMs;

    if (g_frame % kThreadScanEvery == 0 || (camera_live && !g_state.open))
        g_state.script_seen = find_photo_mode_script();
    diagnose(now, camera_live, g_state.script_seen);

    // The fiber is frozen while photo mode holds the world, so a whole session can pass
    // between two ticks. Count camera frames to notice one that opened and closed unseen.
    static uint64_t last_matched = 0;
    const uint64_t matched = g_cam_matched.load(std::memory_order_relaxed);
    if (matched != last_matched && !camera_live && !g_state.open)
        PSP_INFO("photo mode session ended unseen by the fiber (%llu camera frames)",
                 static_cast<unsigned long long>(matched - last_matched));
    last_matched = matched;

    const bool open = camera_live;
    bool held = false;
    const bool held_known = read_world_held(held);

    const bool open_changed = open != g_state.open;
    const bool held_changed = held_known && held != g_state.world_held;

    if (open_changed) {
        g_state.open = open;
        g_state.camera = open ? g_cam.load(std::memory_order_acquire) : 0;
        if (open) {
            PSP_INFO("photo mode opened (camera 0x%llX)",
                     static_cast<unsigned long long>(g_state.camera));
        } else {
            PSP_INFO("photo mode closed");
            g_cam.store(0, std::memory_order_release);
            core::ledger_restore_all();
        }
    }
    if (held_changed) {
        g_state.world_held = held;
        if (g_state.open)
            PSP_INFO("world %s", held ? "held" : "running");
    }
    if (open_changed || (held_changed && g_state.open))
        emit_state(host);
}

const PhotoModeState& photo_mode() noexcept { return g_state; }

bool photo_camera_live() noexcept
{
    const uint64_t seen = g_cam_seen_ms.load(std::memory_order_acquire);
    return seen != 0 && GetTickCount64() - seen <= kCameraGoneMs;
}

namespace {
void log_gate_line(const char* tag) noexcept
{
    const Resolved& r = resolved();
    // The world's immutable-tree node pool (05e): the game stops on an assert when its
    // free list runs dry. Its used count is logged next to the gate, to see whether
    // flying the Studio camera while the world is held is what fills it.
    uint32_t pool_used = 0, pool_head = 0, pool_cap = 0;
    if (const auto pool = core::read<uintptr_t>(core::image().at(kTreePoolRva)); pool && *pool) {
        if (const auto used = core::read<uint32_t>(*pool + 0x10))
            pool_used = *used;
        if (const auto head = core::read<uint32_t>(*pool + 0x20))
            pool_head = *head;
        if (const auto cap = core::read<uint32_t>(*pool + 0x0C))
            pool_cap = *cap;
    }
    static uint32_t last_used = 0;
    const int32_t delta = static_cast<int32_t>(pool_used - last_used);
    last_used = pool_used;
    PSP_INFO("%s: latch=%d mirror=%d bits=%d flag=%d set=%d clear=%d tree pool %u/%u (%.0f%%, %+d)%s", tag,
             read_byte(r.held_latch), read_byte(r.pause_mirror), read_byte(r.pause_bits),
             read_byte(r.pause_flag), read_byte(r.pause_latch_set),
             read_byte(r.pause_latch_clear), pool_used, pool_cap,
             pool_cap ? 100.0 * pool_used / pool_cap : 0.0, delta,
             pool_head == 0xFFFFFFFEu ? " (EMPTY)" : "");
}
} // namespace

} // namespace game
