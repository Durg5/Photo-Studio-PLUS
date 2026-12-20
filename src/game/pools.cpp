#include "game/pools.hpp"

#include "core/hooks.hpp"
#include "core/image.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"
#include "game/photo_mode.hpp"
#include "game/timeflow.hpp"

#include <atomic>

#include <windows.h>
#include <intrin.h>

#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <string>

namespace game {
namespace {

constexpr uint32_t kCtorRva = 0x0554'0EF0;   // (pool, capacity, stride)
constexpr uint32_t kCreateRva = 0x01D4'B870; // the tree pool's only creator
constexpr uint32_t kCreateLen = 0x60;
constexpr uint32_t kTreePoolRva = 0x098C'C210;
constexpr uint32_t kStride = 48;
// The tree packs a root index in 18 bits (0x3E42B70), so capacity must stay under 262144:
// 104000 x 2 fits, x8 broke it (startup assert).
constexpr uint32_t kMaxNodes = 0x40000u;
// Profiles with the big memory budget (Series X / PS5 Pro) ask for 104000 nodes; Series S
// asks for 70000 and asserts ~1 s into the login slideshow if its pool is doubled (Dec 20).
constexpr uint32_t kFullBudgetNodes = 100000;
constexpr uint32_t kAutoGrowPercent = 200;

inline constexpr uint8_t kCtorBytes[] = {0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83,
                                         0xEC, 0x20, 0x44, 0x89, 0xC5, 0x89, 0xD7, 0x8B};

using CtorFn = void(void* pool, uint32_t capacity, uint32_t stride);
CtorFn* g_ctor_orig = nullptr;

// PhotoStudioPlus.ini next to the plugin. `world_pool_percent` under [pools]:
// 0 = auto (default), otherwise 100..500 = that share of the game's own pool size.
UINT ini_pool_percent() noexcept
{
    HMODULE self = nullptr;
    wchar_t path[MAX_PATH] = {};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(&ini_pool_percent), &self) ||
        !GetModuleFileNameW(self, path, MAX_PATH))
        return 0;
    std::wstring p = path;
    const size_t dot = p.find_last_of(L'.');
    p = (dot == std::wstring::npos ? p : p.substr(0, dot)) + L".ini";
    return GetPrivateProfileIntW(L"pools", L"world_pool_percent", 0, p.c_str());
}

// The runner passes the console profile on the command line (`--console series-s`).
bool low_memory_profile_cmdline() noexcept
{
    const wchar_t* cmd = GetCommandLineW();
    if (!cmd)
        return false;
    std::wstring c = cmd;
    for (auto& ch : c)
        ch = static_cast<wchar_t>(towlower(ch));
    return c.find(L"series-s") != std::wstring::npos || c.find(L"lockhart") != std::wstring::npos;
}

uint32_t grown_capacity(uint32_t capacity) noexcept
{
    const UINT ini = ini_pool_percent();
    const bool low_cmd = low_memory_profile_cmdline();
    const bool low_size = capacity < kFullBudgetNodes;
    UINT percent;
    const char* why;
    if (ini != 0) {
        percent = std::clamp<UINT>(ini, 100, 500);
        why = "ini world_pool_percent";
    } else if (low_cmd || low_size) {
        percent = 100;
        why = low_cmd ? "auto: Series S profile, stock size" : "auto: small-budget profile, stock size";
    } else {
        percent = kAutoGrowPercent;
        why = "auto: full-budget profile";
    }
    uint64_t want = uint64_t{capacity} * percent / 100;
    if (want >= kMaxNodes)
        want = kMaxNodes - 1;
    PSP_INFO("pools: world tree pool %u -> %u nodes (%s)", capacity, static_cast<uint32_t>(want), why);
    return static_cast<uint32_t>(want);
}

void ctor_detour(void* pool, uint32_t capacity, uint32_t stride)
{
    const auto ret = reinterpret_cast<uintptr_t>(_ReturnAddress());
    const uintptr_t create = core::image().at(kCreateRva);
    if (stride == kStride && ret >= create && ret < create + kCreateLen && capacity > 0)
        capacity = grown_capacity(capacity);
    g_ctor_orig(pool, capacity, stride);
}

constexpr uint32_t kGuardStartPercent = 70;
constexpr uint32_t kGuardFrames = 10;
constexpr uint64_t kGuardCooldownMs = 1000;

bool pool_counts(uint32_t& used, uint32_t& cap) noexcept
{
    const auto pool = core::read<uintptr_t>(core::image().at(kTreePoolRva));
    if (!pool || !*pool)
        return false;
    const auto u = core::read<uint32_t>(*pool + 0x10);
    const auto c = core::read<uint32_t>(*pool + 0x0C);
    if (!u || !c || !*c)
        return false;
    used = *u;
    cap = *c;
    return true;
}

} // namespace

void pools_camera_frame() noexcept
{
    static uint32_t frames = 0; // >0 while the guard owns the released passes
    static uint32_t start_used = 0;
    static uint64_t last_end_ms = 0;
    uint32_t used = 0, cap = 0;
    if (!pool_counts(used, cap))
        return;
    if (frames > 0) {
        ++frames;
        if (frames > kGuardFrames) {
            timeflow_release(false);
            timeflow_set_scale(1.0f);
            PSP_INFO("pools: tree pool %u -> %u of %u after %u released frames", start_used, used,
                     cap, frames - 1);
            frames = 0;
            last_end_ms = GetTickCount64();
        }
        return;
    }
    if (uint64_t{used} * 100 < uint64_t{cap} * kGuardStartPercent || timeflow_released() ||
        GetTickCount64() - last_end_ms < kGuardCooldownMs)
        return;
    bool held = false;
    if (!read_world_held(held) || !held)
        return;
    start_used = used;
    frames = 1;
    timeflow_set_scale(0.001f);
    timeflow_release(true);
}

bool pools_install() noexcept
{
    // If the pool already exists, the hook would never see it; say so.
    if (const auto pool = core::read<uintptr_t>(core::image().at(kTreePoolRva)); pool && *pool) {
        const auto cap = core::read<uint32_t>(*pool + 0x0C);
        PSP_WARN("pools: world tree pool already created (%u nodes); it cannot be enlarged now",
                 cap ? *cap : 0);
        return false;
    }
    return core::hook("pool constructor", kCtorRva, &ctor_detour, &g_ctor_orig, kCtorBytes);
}

} // namespace game
