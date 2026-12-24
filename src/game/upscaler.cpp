#include "game/upscaler.hpp"

#include <cstring>

#include "core/hooks.hpp"
#include "core/image.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"
#include "core/trace.hpp"
#include "core/restore.hpp"
#include "game/sites.hpp"

#include <windows.h>

#include <atomic>
#include <cstdint>

namespace game {

namespace {

// The upscaler API's dispatch entry: (context, description). The description starts with
// its 64-bit type; the upscale type carries a one-byte "camera moved discontinuously" flag.
using DispatchFn = int32_t(void* context, void* desc);
DispatchFn* g_orig = nullptr;
std::atomic<bool> g_live{false};
std::atomic<bool> g_force{false};
std::atomic<uint32_t> g_dispatches{0};
std::atomic<uint32_t> g_forced{0};
// One-shot history reset request (set from the capture thread after a size change).
std::atomic<bool> g_kick{false};

constexpr uint64_t kUpscaleType = 0x0001'0001;
constexpr uintptr_t kResetOffset = 408;

int32_t dispatch_detour(void* context, void* desc)
{
    if (desc) {
        uint64_t type = 0;
        const auto at = reinterpret_cast<uintptr_t>(desc);
        if (core::guarded_copy(&type, at, sizeof type) && type == kUpscaleType) {
            g_dispatches.fetch_add(1, std::memory_order_relaxed);
            // Render size and output size sit just before the reset flag (render w/h, output
            // w/h, then sharpening, sharpness, frame time, pre-exposure, reset). Logged when
            // they change: the ratio is the game's upscaler quality setting.
            uint32_t sz[4] = {};
            if (core::guarded_copy(sz, at + kResetOffset - 32, sizeof sz)) {
                static uint32_t s_last[4] = {};
                if (std::memcmp(sz, s_last, sizeof sz) != 0) {
                    std::memcpy(s_last, sz, sizeof sz);
                    core::trace_quiet("upscaler", "renders %ux%u for %ux%u", sz[0], sz[1], sz[2], sz[3]);
                    if (sz[2] && sz[3])
                        PSP_INFO("upscaler: renders %ux%u for %ux%u output (%.0f%% scale)", sz[0], sz[1],
                                 sz[2], sz[3], 100.0 * sz[0] / sz[2]);
                }
            }
            if (g_force.load(std::memory_order_acquire) ||
                g_kick.exchange(false, std::memory_order_acq_rel)) {
                const uint8_t one = 1;
                if (core::guarded_store(at + kResetOffset, &one, 1))
                    g_forced.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    return g_orig(context, desc);
}

// Fallback when the hook engine cannot take the 6-byte thunk: the thunk jumps through an
// import slot, so the slot itself is pointed at the detour (and put back at unload).
uintptr_t g_slot = 0;

bool swap_slot(void* want, void* expect) noexcept
{
    DWORD old = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(g_slot), sizeof(void*), PAGE_READWRITE, &old))
        return false;
    auto* slot = reinterpret_cast<void* volatile*>(g_slot);
    const bool ok = InterlockedCompareExchangePointer(const_cast<void**>(slot), want, expect) == expect;
    DWORD unused = 0;
    VirtualProtect(reinterpret_cast<void*>(g_slot), sizeof(void*), old, &unused);
    return ok;
}

} // namespace

bool upscaler_install() noexcept
{
    bool ok = core::hook("upscaler dispatch", sites::kUpscaleDispatch.rva, &dispatch_detour,
                         &g_orig, sites::kUpscaleDispatch.expected);
    if (!ok && core::image_matches(sites::kUpscaleDispatch.rva, sites::kUpscaleDispatch.expected)) {
        const uintptr_t thunk = core::image().at(sites::kUpscaleDispatch.rva);
        int32_t disp = 0;
        if (core::guarded_copy(&disp, thunk + 2, sizeof disp)) {
            g_slot = thunk + 6 + static_cast<intptr_t>(disp);
            void* target = nullptr;
            if (core::guarded_copy(&target, g_slot, sizeof target) && target) {
                g_orig = reinterpret_cast<DispatchFn*>(target);
                ok = swap_slot(reinterpret_cast<void*>(&dispatch_detour), target);
                PSP_INFO("upscaler dispatch: %s through its import slot", ok ? "hooked" : "not hooked");
            }
        }
        if (!ok)
            g_slot = 0;
    }
    g_live.store(ok, std::memory_order_release);
    return ok;
}

void upscaler_uninstall() noexcept
{
    g_live.store(false, std::memory_order_release);
    g_force.store(false, std::memory_order_release);
    if (g_slot && g_orig) {
        if (swap_slot(reinterpret_cast<void*>(g_orig), reinterpret_cast<void*>(&dispatch_detour)))
            Sleep(50); // let a call already inside the detour return before the plugin unloads
        g_slot = 0;
    }
}


void upscaler_force_reset(bool on) noexcept
{
    if (on) {
        g_forced.store(0, std::memory_order_relaxed);
        g_dispatches.store(0, std::memory_order_relaxed);
    }
    g_force.store(on, std::memory_order_release);
}

// --- Series S native render scale (pass 11) --------------------------------------------
// 0x028EF680 returns f32 0x0615D95C (2/3) when its
// object +0x90 Series-S flag is set, else f32 0x05FC6ED8 (1.0): stock photo mode on a
// Series S renders at 2/3 and upscales (the 1712x960 capture). Patching the Series-S
// constant to 1.0 makes the game compute a native render size through its own path; on
// other profiles the constant is not consulted, so the patch is inert there. Expected
// bytes are the f32 2/3 bit pattern; a mismatch (another mod, a new build) refuses.
void upscaler_kick_reset() noexcept { g_kick.store(true, std::memory_order_release); }

bool upscaler_pin_native(bool on) noexcept
{
    // f32 0.6666667 and f32 1.0, little endian (verified in the pinned exe).
    constexpr uint8_t kTwoThirds[4] = {0xAB, 0xAA, 0x2A, 0x3F};
    constexpr uint8_t kOne[4] = {0x00, 0x00, 0x80, 0x3F};
    const uintptr_t at = core::image().at(sites::kFsrScaleSeriesS);
    if (on) {
        const bool ok = core::patch_bytes("fsr native scale", at, kTwoThirds, kOne);
        if (ok) {
            upscaler_kick_reset(); // restart upscaler history at the new size
            PSP_INFO("upscaler: Series-S render scale pinned to native for the capture");
        }
        return ok;
    }
    return core::ledger_restore("fsr native scale");
}

bool upscaler_live() noexcept { return g_live.load(std::memory_order_acquire); }
uint32_t upscaler_dispatches() noexcept { return g_dispatches.load(std::memory_order_relaxed); }
uint32_t upscaler_forced() noexcept { return g_forced.load(std::memory_order_relaxed); }

} // namespace game
