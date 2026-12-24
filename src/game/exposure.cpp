#include "game/exposure.hpp"

#include "core/hooks.hpp"
#include "capture/grab.hpp"
#include "core/image.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"
#include "core/settings.hpp"
#include "core/trace.hpp"
#include "game/exposure_hold.hpp"
#include "game/photo_mode.hpp"

#include <windows.h>

#include <cstdint>

namespace game {
namespace {

// Last exposure step of the frame's view packet: (packet). Called once a frame, from one place,
// before the packet is copied for the graphics card.
constexpr uint32_t kFinishRva = 0x028F'8850;
inline constexpr uint8_t kFinishBytes[] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30, 0xC5,
                                           0xF8, 0x29, 0x74, 0x24, 0x20, 0xC5, 0xFA, 0x10,
                                           0x89, 0x70, 0x01, 0x00, 0x00};
constexpr uintptr_t kRange = 0x170; // f32 min, f32 max
constexpr uintptr_t kBias = 0x188;  // f32, added to the metered value
// The value on screen, read back from the graphics card into two slots in turn.
constexpr uint32_t kSlotRva = 0x0765'9808;    // u32, the slot being written
constexpr uint32_t kReadbackRva = 0x0765'980C; // f32 x2

using FinishFn = void(void* packet);
FinishFn* g_orig = nullptr;
ExposureHold g_hold; // only on the thread that runs the hook

void finish_detour(void* packet)
{
    g_orig(packet);
    if (!core::setting_on(core::Setting::HoldExposure) || !photo_camera_live()) {
        const uint64_t now = GetTickCount64();
        static uint64_t s_gone = 0;
        if (!g_hold.held()) {
            s_gone = 0;
        } else if (s_gone == 0) {
            s_gone = now;
        } else if (!core::setting_on(core::Setting::HoldExposure) ||
                   now - s_gone > ExposureHold::kSameSessionMs) {
            g_hold.release();
            s_gone = 0;
            PSP_INFO("exposure: the game adapts again");
        }
        return;
    }
    const uintptr_t at = reinterpret_cast<uintptr_t>(packet);
    ExposureHold::Range range{};
    float bias = 0.0f, shown[2] = {};
    uint32_t slot = 0;
    if (!core::guarded_copy(&range, at + kRange, sizeof range) ||
        !core::guarded_copy(&bias, at + kBias, sizeof bias) ||
        !core::guarded_copy(&slot, core::image().at(kSlotRva), sizeof slot) || slot > 1 ||
        !core::guarded_copy(shown, core::image().at(kReadbackRva), sizeof shown))
        return;
    if (core::trace_on()) {
        core::trace_quiet("exposure", "on screen %.4f, bias %.4f, game range %.3f to %.3f, held %s %.4f",
                          shown[1 - slot], bias, range.min, range.max, g_hold.held() ? "at" : "not,",
                          g_hold.value());
        if (capture::grab_shooting())
            core::trace("exposure frame: on screen %.4f, bias %.4f", shown[1 - slot], bias);
    }
    const bool was = g_hold.held();
    const float before = g_hold.value();
    const auto held = g_hold.frame(shown[1 - slot], bias, range, GetTickCount64());
    if (!held)
        return;
    if (!core::guarded_store(at + kRange, &*held, sizeof *held))
        return;
    if (!was || before != g_hold.value())
        PSP_INFO("exposure: held at %.3f (game range %.2f to %.2f, bias %.3f)",
                 g_hold.value(), range.min, range.max, bias);
}

} // namespace

bool exposure_install() noexcept
{
    return core::hook("exposure", kFinishRva, &finish_detour, &g_orig, kFinishBytes);
}

} // namespace game
