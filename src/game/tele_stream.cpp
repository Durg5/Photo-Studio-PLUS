#include "game/tele_stream.hpp"

#include "core/hooks.hpp"
#include "core/image.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"
#include "core/trace.hpp"
#include "core/settings.hpp"
#include "game/follow.hpp"
#include "game/photo_mode.hpp"
#include "game/sites.hpp"
#include "game/tele_limit.hpp"

#include <windows.h>
#include <dxgi1_4.h>
#include <winrt/base.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <string>

namespace game {
namespace {

// Texture streaming view update: (view, params). Fills the view's scales from the camera.
constexpr uint32_t kViewUpdateRva = 0x0077'0B10;
inline constexpr uint8_t kViewUpdateBytes[] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x70, 0xC5,
                                               0xF8, 0x29, 0x7C, 0x24, 0x60, 0xC5, 0xF8, 0x29};
constexpr uint32_t kViewScales = 0xC28; // f32 x3: view area, area / reference, area x constant

// Read for the log only.
constexpr uint32_t kBudgetScaleRva = 0x0712'9328; // f32, the game's own distance scale
constexpr uint32_t kOverBudgetRva = 0x0712'9398;  // i64 bytes, used - budget
constexpr uint32_t kTreePoolRva = 0x098C'C210;

// The game's own texture memory: a budget fixed per console profile, not taken from the card.
// When a request does not fit, the game raises the pressure flag and lowers detail until one
// does. The code that uses each value is compared first, addresses included.
constexpr uint32_t kPoolBudgetRva = 0x09C3'E060; // i64 bytes
constexpr uint32_t kPoolUsedRva = 0x098D'26D8;   // i64 bytes
constexpr uint32_t kPressureRva = 0x098C'C2A6;   // u8, 1 while requests do not fit
constexpr uint32_t kPoolBudgetGetRva = 0x0067'E510;
constexpr uint32_t kPoolUsedGetRva = 0x0067'E520;
constexpr uint32_t kPressureSetRva = 0x0227'9AE2;
inline constexpr uint8_t kPoolBudgetGet[] = {0x48, 0x8B, 0x05, 0x49, 0xFB, 0x5B, 0x09, 0xC3};
inline constexpr uint8_t kPoolUsedGet[] = {0x48, 0x8B, 0x05, 0xB1, 0x41, 0x25, 0x09, 0xC3};
inline constexpr uint8_t kPressureSet[] = {0xC6, 0x05, 0xBD, 0x27, 0x65, 0x07, 0x01};

constexpr uint64_t kSampleMs = 250;
constexpr uint64_t kLogMs = 2000;
constexpr double kMb = 1024.0 * 1024.0;

using ViewUpdateFn = void(void* view, void* params);
ViewUpdateFn* g_update_orig = nullptr;

std::atomic<float> g_limit{0.0f};     // zoom the views may ask for; 0 = off
std::atomic<float> g_peak_area{0.0f}; // largest area scale asked for since the last sample
std::atomic<uint32_t> g_updates{0}, g_limited{0};
bool g_installed = false;
bool g_pool_known = false; // the game's texture memory can be read on this build

void view_update_detour(void* view, void* params)
{
    g_update_orig(view, params);
    if (!photo_camera_live())
        return;
    const uintptr_t at = reinterpret_cast<uintptr_t>(view) + kViewScales;
    float s[3] = {};
    if (!core::guarded_copy(s, at, sizeof s) || !std::isfinite(s[1]))
        return;
    g_updates.fetch_add(1, std::memory_order_relaxed);
    float peak = g_peak_area.load(std::memory_order_relaxed);
    while (s[1] > peak && !g_peak_area.compare_exchange_weak(peak, s[1], std::memory_order_relaxed)) {
    }
    const float k = tele_factor(s[1], g_limit.load(std::memory_order_relaxed));
    if (k >= 1.0f)
        return;
    for (float& v : s)
        v *= k;
    if (core::guarded_store(at, s, sizeof s))
        g_limited.fetch_add(1, std::memory_order_relaxed);
}

int ini_limit() noexcept { return core::setting(core::Setting::TeleLimit); }

// This process's use of the graphics card and what the system lets it have.
struct Vram {
    winrt::com_ptr<IDXGIAdapter3> adapter;
    bool tried = false;

    static bool query(IDXGIAdapter3* a, DXGI_QUERY_VIDEO_MEMORY_INFO& info) noexcept
    {
        return SUCCEEDED(a->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) &&
               info.Budget != 0;
    }

    // The adapter this process uses most is the one the game renders on.
    void find() noexcept
    {
        tried = true;
        winrt::com_ptr<IDXGIFactory1> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put()))))
            return;
        uint64_t most = 0;
        for (UINT i = 0;; ++i) {
            winrt::com_ptr<IDXGIAdapter1> a;
            if (FAILED(factory->EnumAdapters1(i, a.put())))
                break;
            const auto a3 = a.try_as<IDXGIAdapter3>();
            DXGI_QUERY_VIDEO_MEMORY_INFO info{};
            if (a3 && query(a3.get(), info) && info.CurrentUsage > most) {
                most = info.CurrentUsage;
                adapter = a3;
            }
        }
    }

    bool read(uint64_t& used, uint64_t& budget) noexcept
    {
        if (!tried)
            find();
        DXGI_QUERY_VIDEO_MEMORY_INFO info{};
        if (!adapter || !query(adapter.get(), info))
            return false;
        used = info.CurrentUsage;
        budget = info.Budget;
        return true;
    }
};
Vram g_vram;

// Distance from the camera to the player (or their vehicle) in metres, -1 when unknown.
double player_distance(uintptr_t cam_obj) noexcept
{
    struct Packed {
        float x, y, z;
        int16_t cell_x, cell_y;
    };
    const auto p = core::read<Packed>(cam_obj + sites::cam::kPosition);
    FollowPose f;
    if (!p || !follow_read(f))
        return -1.0;
    const double dx = p->cell_x * static_cast<double>(sites::cam::kCellSize) + p->x - f.pos[0];
    const double dy = p->cell_y * static_cast<double>(sites::cam::kCellSize) + p->y - f.pos[1];
    const double dz = p->z - f.pos[2];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

} // namespace

bool tele_stream_install() noexcept
{
    g_installed = core::hook("texture streaming view", kViewUpdateRva, &view_update_detour,
                             &g_update_orig, kViewUpdateBytes);
    g_pool_known = core::image_matches(kPoolBudgetGetRva, kPoolBudgetGet) &&
                   core::image_matches(kPoolUsedGetRva, kPoolUsedGet) &&
                   core::image_matches(kPressureSetRva, kPressureSet);
    if (g_installed && !g_pool_known)
        PSP_WARN("streaming: the game's texture memory is not readable on this build; the lens "
                 "limit follows the graphics card only");
    return g_installed;
}

void tele_stream_camera_frame(uintptr_t cam_obj, bool fresh) noexcept
{
    static TeleLimit limiter;
    static uint64_t last_ms = 0, log_ms = 0;
    static float said_zoom = 0, said_limit = 0;
    static double said_used = 0;
    static float window_zoom = 0;
    static bool short_sample = false, short_window = false, said_short = false;
    if (!g_installed)
        return;
    const uint64_t now = GetTickCount64();
    if (fresh) {
        limiter.reset(static_cast<float>(ini_limit()));
        g_limit.store(limiter.limit, std::memory_order_relaxed);
        g_peak_area.store(0.0f, std::memory_order_relaxed);
        g_updates.store(0, std::memory_order_relaxed);
        g_limited.store(0, std::memory_order_relaxed);
        window_zoom = 0;
        short_sample = short_window = said_short = false;
        log_ms = 0;
        last_ms = now;
        PSP_INFO("streaming: photo mode opened, lens limit %.0fx%s", limiter.ceiling,
                 limiter.ceiling > 0 ? "" : " (off, logging only)");
        return;
    }
    // Changed from a menu or in the file: starts over from the new limit.
    if (const auto want = static_cast<float>(ini_limit()); want != limiter.ceiling) {
        limiter.reset(want);
        g_limit.store(limiter.limit, std::memory_order_relaxed);
        PSP_INFO("streaming: lens limit now %.0fx", limiter.ceiling);
    }
    // Looked at every frame: the game may raise it only briefly.
    if (g_pool_known && core::read<uint8_t>(core::image().at(kPressureRva)).value_or(0) == 1)
        short_sample = true;
    if (now - last_ms < kSampleMs)
        return;
    // A long gap (a stall) counts as one second at most.
    const double dt = std::min<uint64_t>(now - last_ms, 1000) / 1000.0;
    last_ms = now;

    const float zoom = std::sqrt(g_peak_area.exchange(0.0f, std::memory_order_relaxed));
    window_zoom = std::max(window_zoom, zoom);
    uint64_t used = 0, budget = 0;
    const bool known = g_vram.read(used, budget);
    const double share = known ? static_cast<double>(used) / static_cast<double>(budget) : -1.0;
    int64_t pool_bytes = 0, pool_budget = 0;
    if (g_pool_known) {
        pool_bytes = core::read<int64_t>(core::image().at(kPoolUsedRva)).value_or(0);
        pool_budget = core::read<int64_t>(core::image().at(kPoolBudgetRva)).value_or(0);
    }
    const double pool_share =
        pool_budget > 0 ? static_cast<double>(pool_bytes) / static_cast<double>(pool_budget) : -1.0;
    if (zoom > 0.0f) // 0: no view was updated in this window
        limiter.step(memory_share(share, pool_share, short_sample), zoom, dt);
    short_window |= short_sample;
    short_sample = false;
    g_limit.store(limiter.limit, std::memory_order_relaxed);

    core::trace_quiet("memory",
                      "video memory %.0f of %.0f MB, game textures %.0f of %.0f MB%s, zoom %.2fx, limit %.2fx",
                      static_cast<double>(used) / kMb, static_cast<double>(budget) / kMb,
                      static_cast<double>(pool_bytes) / kMb, static_cast<double>(pool_budget) / kMb,
                      short_window ? " FULL" : "", zoom, limiter.limit);
    if (now - log_ms < kLogMs)
        return;
    const double used_mb = static_cast<double>(used) / kMb;
    const bool changed = log_ms == 0 || std::fabs(window_zoom - said_zoom) > 0.1f * said_zoom ||
                         std::fabs(limiter.limit - said_limit) > 0.05f * said_limit ||
                         std::fabs(used_mb - said_used) > 150.0 || short_window != said_short;
    if (!changed)
        return;
    log_ms = now;
    said_zoom = window_zoom;
    said_limit = limiter.limit;
    said_used = used_mb;
    said_short = short_window;
    const auto fov = core::read<float>(cam_obj + sites::cam::kFov);
    const auto scale = core::read<float>(core::image().at(kBudgetScaleRva));
    const auto over = core::read<int64_t>(core::image().at(kOverBudgetRva));
    uint32_t pool_used = 0, pool_cap = 0;
    if (const auto pool = core::read<uintptr_t>(core::image().at(kTreePoolRva)); pool && *pool) {
        pool_used = core::read<uint32_t>(*pool + 0x10).value_or(0);
        pool_cap = core::read<uint32_t>(*pool + 0x0C).value_or(0);
    }
    const float given = limiter.limit > 0 ? std::min(window_zoom, limiter.limit) : window_zoom;
    PSP_DEBUG("streaming: fov %.1f, player %.0f m, zoom asked %.1fx given %.1fx (limit %.1fx), "
             "vram %.0f/%.0f MB (%.0f%%), game textures %.0f/%.0f MB%s, game scale %.2f over %+.0f MB, pool %u/%u, "
             "views %u limited %u",
             fov.value_or(-1.0f), player_distance(cam_obj), window_zoom, given, limiter.limit,
             used_mb, static_cast<double>(budget) / kMb, known ? share * 100.0 : -1.0,
             static_cast<double>(pool_bytes) / kMb, static_cast<double>(pool_budget) / kMb,
             short_window ? " FULL" : "", scale.value_or(-1.0f), static_cast<double>(over.value_or(0)) / kMb, pool_used,
             pool_cap, g_updates.exchange(0, std::memory_order_relaxed),
             g_limited.exchange(0, std::memory_order_relaxed));
    window_zoom = 0;
    short_window = false;
}

void tele_stream_uninstall() noexcept
{
    g_installed = false;
    g_vram.adapter = nullptr;
    g_vram.tried = false;
}

} // namespace game
