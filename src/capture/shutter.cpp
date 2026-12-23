#include "capture/shutter.hpp"

#include "capture/grab.hpp"

#include "core/hooks.hpp"
#include "core/image.hpp"
#include "core/memory.hpp"
#include "core/log.hpp"
#include "game/follow.hpp"
#include "game/resolve.hpp"
#include "game/sites.hpp"

#include <windows.h>

#include <atomic>

namespace capture {

namespace {

// How long the game's shutter call is held open for our own frames. It is the only time the
// screen has no menu, legend or reticle on it, so it covers the longest capture (each capture
// has its own, shorter limit) instead of letting the menu back in after 15 s.
constexpr uint32_t kShutterWaitMs = 240'000;
// Off: holding the take at pending did not keep photo mode's UI hidden (the menu came back
// during the exposure), and the in-car stall happened all the same.
constexpr bool kAsyncLongExposure = false;
// In a vehicle only (test, 2026-12-16 live run): with the barrier rescue in place the freeze moved
// to a world step (0x3D96050 -> 0x2BB54F0) waiting on one outstanding item in busy counter 4 of
// *(0x7C17A00), while the game thread that made this call sat inside it for the whole exposure.
// Returning at once in a car shows whether that held thread is what the item waits for.
constexpr bool kAsyncInVehicle = false; // live run 19:52: same freeze with the take thread free

// long TakeScreenshot(void* user, void* result): result is the platform's
// small "local id + type" record, filled on success.
using TakeScreenshotFn = long(void* user, void* result);
TakeScreenshotFn* g_take_orig = nullptr;
std::atomic<unsigned> g_requests{0};

// Long exposures: the platform call returns at once (the world has to run, and the game's
// update waits on the job thread this call runs on), and the take sequence is held at
// "pending" until our capture is done, which keeps photo mode's UI hidden just the same.
using TakeStateFn = uint64_t(uint64_t, uint64_t, uint64_t, uint64_t);
TakeStateFn* g_take_state_orig = nullptr;

// Game-heap participation (sites.hpp kHeapLeave/kHeapEnter). The take runs on a game
// thread that holds a shared hold on its heap context; blocking here for a whole long
// exposure with that hold kept starved every collection, and the update thread waiting
// behind the collection stopped the world (the in-car stall: update thread parked in
// heap enter, this detour parked in its frame wait). Holding the take is fine; holding
// the heap while doing it is not, so the hold is dropped for the wait and taken back after.
// Off: the first in-car run showed the take thread holds no heap context (holds -1), so
// this was not the stall. Kept for reference.
constexpr bool kLeaveHeapWhileHeld = false;
struct HeapToken {
    int32_t ctx;
    int32_t count;
};
using HeapLeaveFn = HeapToken*(HeapToken*, int32_t);
using HeapEnterFn = uint64_t(HeapToken*);
HeapLeaveFn* g_heap_leave = nullptr;
HeapEnterFn* g_heap_enter = nullptr;
std::atomic<bool> g_take_hooked{false};
std::atomic<uint64_t> g_async_ticket{0}; // 0: no capture held
ULONGLONG g_async_started = 0;

uint64_t take_state_detour(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4)
{
    const uint64_t ticket = g_async_ticket.load(std::memory_order_acquire);
    if (ticket && static_cast<uint8_t>(a1) == 0) {
        uint32_t state = 0;
        const uintptr_t word = core::image().at(game::sites::kTakeStateWord);
        if (core::guarded_copy(&state, word, sizeof state) && state == 3) {
            if (!grab_capture_done(ticket) && GetTickCount64() - g_async_started < 60'000)
                return 1;
            g_async_ticket.store(0, std::memory_order_release);
            PSP_INFO("shutter: capture finished in %llu ms; the take goes on",
                     static_cast<unsigned long long>(GetTickCount64() - g_async_started));
        }
    }
    return g_take_state_orig(a1, a2, a3, a4);
}

long take_screenshot_detour(void* user, void* result)
{
    // The plugin owns the save: the platform's own capture is not called (runners
    // may not implement it). The game is told the shot succeeded.
    (void)user;
    (void)result;
    const unsigned n = g_requests.fetch_add(1, std::memory_order_relaxed) + 1;
    PSP_INFO("shutter: request %u", n);
    // Photo mode hides its menu, legend and reticle for as long as this call runs, and puts
    // them back the moment it returns. So the frames have to be taken inside this call: a
    // request that returns at once lets the menu reappear halfway through an accumulation,
    // which is exactly how it ended up in the picture.
    // Both switches constexpr-off folds the old `if (async && ...)` to a constant
    // conditional, which MSVC /W4+/WX rejects (C4127). Wrapping the fold in `if constexpr`
    // keeps the async path documented and switchable and warning-clean in every flag state.
    if constexpr (kAsyncLongExposure || kAsyncInVehicle) {
        // Ternary, not a || chain: with both switches off a chain folds `async` to a
        // constant and the if below becomes a constant conditional again (C4127, /WX).
        // Selecting the runtime call keeps the condition non-constant in every switch state.
        const bool async = kAsyncLongExposure ? true : game::follow_in_vehicle();
        if (async && grab_exposure_us() > 0 && g_take_hooked.load(std::memory_order_relaxed)) {
            g_async_started = GetTickCount64();
            g_async_ticket.store(grab_capture_start(), std::memory_order_release);
            PSP_INFO("shutter: long exposure runs beside the game; the take waits for it");
            return 0;
        }
    }
    const ULONGLONG started = GetTickCount64();
    HeapToken token{-1, -1};
    const bool left = kLeaveHeapWhileHeld && g_heap_leave && g_heap_enter;
    if (left) {
        g_heap_leave(&token, 4);
        PSP_INFO("shutter: left the game heap for the wait (context %d, holds %d)", token.ctx,
                 token.count);
    }
    (void)grab_capture_blocking(kShutterWaitMs);
    if (left)
        g_heap_enter(&token);
    const ULONGLONG took = GetTickCount64() - started;
    if (took >= kShutterWaitMs)
        PSP_WARN("shutter: capture still running after %llu ms; the menu may be back",
                 static_cast<unsigned long long>(took));
    else
        PSP_INFO("shutter: capture finished in %llu ms with the screen's UI hidden",
                 static_cast<unsigned long long>(took));
    return 0;
}

} // namespace

bool shutter_install() noexcept
{
    if (!game::resolved().screenshot)
        return false;
    if (core::image_matches(game::sites::kHeapLeave.rva, game::sites::kHeapLeave.expected) &&
        core::image_matches(game::sites::kHeapEnter.rva, game::sites::kHeapEnter.expected)) {
        g_heap_leave = reinterpret_cast<HeapLeaveFn*>(core::image().at(game::sites::kHeapLeave.rva));
        g_heap_enter = reinterpret_cast<HeapEnterFn*>(core::image().at(game::sites::kHeapEnter.rva));
    } else {
        PSP_WARN("shutter: game heap sites do not match; the take holds the heap while it waits");
    }
    if (core::hook("photo take state", game::sites::kTakeState.rva, &take_state_detour,
                   &g_take_state_orig, game::sites::kTakeState.expected))
        g_take_hooked.store(true, std::memory_order_relaxed);
    return core::hook("platform screenshot call", game::sites::kScreenshot.rva,
                      &take_screenshot_detour, &g_take_orig, game::sites::kScreenshot.expected);
}

} // namespace capture
