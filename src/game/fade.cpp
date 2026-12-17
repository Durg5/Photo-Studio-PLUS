#include "game/fade.hpp"

#include "core/hooks.hpp"
#include "core/image.hpp"
#include "core/log.hpp"
#include "core/restore.hpp"
#include "game/photo_mode.hpp"

#include <array>
#include <atomic>
#include <cstdint>

namespace game {

namespace {

// The per-node alpha ramp (05h): moves byte [node+0x90] toward the byte target at
// [desc+0], 51 a frame, and zeroes it outright when the camera is inside the node.
constexpr uint32_t kRampRva = 0x0262'8250;
constexpr std::array<uint8_t, 16> kRampBytes = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                                                0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x48};
// Low nibble of [node+0x96]: the node type. People are type 5 (the player's record).
constexpr uint8_t kPersonType = 5;

using RampFn = uint64_t(uint8_t* node, uint8_t* desc, uint64_t a3, uint64_t a4, uint64_t a5,
                        uint64_t a6, uint64_t a7);
RampFn* g_ramp_orig = nullptr;
std::atomic<uint64_t> g_kept{0};
std::atomic<uint64_t> g_calls{0};
std::atomic<uint64_t> g_live_calls{0};
std::atomic<uint64_t> g_person_calls{0};
std::atomic<uint64_t> g_dropped{0};
std::atomic<uint32_t> g_last_type{0};

uint64_t ramp_detour(uint8_t* node, uint8_t* desc, uint64_t a3, uint64_t a4, uint64_t a5,
                     uint64_t a6, uint64_t a7)
{
    g_calls.fetch_add(1, std::memory_order_relaxed);
    const bool live = node && desc && photo_camera_live();
    if (live) {
        g_live_calls.fetch_add(1, std::memory_order_relaxed);
        if (node[0x90] != 0xFF)
            g_last_type.store(node[0x96], std::memory_order_relaxed);
    }
    if (!live || (node[0x96] & 0x0F) != kPersonType) {
        const uint64_t r = g_ramp_orig(node, desc, a3, a4, a5, a6, a7);
        if (live && node[0x90] != 0xFF)
            g_dropped.fetch_add(1, std::memory_order_relaxed);
        return r;
    }
    g_person_calls.fetch_add(1, std::memory_order_relaxed);
    const uint8_t target = desc[0];
    desc[0] = 0xFF;
    const uint64_t r = g_ramp_orig(node, desc, a3, a4, a5, a6, a7);
    desc[0] = target;
    if (node[0x90] != 0xFF) {
        node[0x90] = 0xFF;
        if (g_kept.fetch_add(1, std::memory_order_relaxed) == 0)
            PSP_INFO("close-up: kept a person opaque in front of the camera");
    }
    return r;
}

// The entity alpha setter behind SET_ENTITY_ALPHA (live 2026-12-15): writes the alpha
// override for an entity. While photo mode is open the game calls it every frame for a
// person the camera is close to, lowering the alpha to 0 - that is the close-up vanish.
constexpr uint32_t kSetAlphaRva = 0x03C2'7EC0;
constexpr std::array<uint8_t, 16> kSetAlphaBytes = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48,
                                                    0x85, 0xC9, 0x74, 0x6F, 0x44, 0x89, 0xC3, 0x45};
// [entity+0x30]: entity kind; 3 is a person (player and NPCs).
constexpr uint8_t kPersonKind = 3;

using SetAlphaFn = void(uint8_t* entity, uint32_t alpha, uint8_t skin);
SetAlphaFn* g_set_alpha_orig = nullptr;
std::atomic<uint64_t> g_alpha_kept{0};

void set_alpha_detour(uint8_t* entity, uint32_t alpha, uint8_t skin)
{
    if (entity && alpha < 255 && photo_camera_live() && entity[0x30] == kPersonKind) {
        if (g_alpha_kept.fetch_add(1, std::memory_order_relaxed) == 0)
            PSP_INFO("close-up: kept a person drawn (alpha %u asked) while photo mode is open",
                     alpha);
        alpha = 255;
    }
    g_set_alpha_orig(entity, alpha, skin);
}

// When the camera is inside a person the scene code saves the person's visibility bits
// (0x2 and 0x800 of [entity+0x98]) and clears them through 0x2751210(entity, mask, 0):
// the hard vanish (live 2026-12-15). Its call is skipped while photo mode is open.
constexpr uint32_t kHideCallRva = 0x04A1'F2F0;
constexpr uint8_t kHideCall[] = {0xE8, 0x1B, 0x1F, 0xD3, 0xFD};
constexpr uint8_t kHideNop[] = {0x0F, 0x1F, 0x44, 0x00, 0x00};

} // namespace

void fade_camera_frame(bool fresh) noexcept
{
    if (!fresh)
        return;
    if (core::patch_bytes("close-up hide", core::image().at(kHideCallRva), kHideCall, kHideNop))
        PSP_INFO("close-up: people stay drawn with the camera inside them");
    else
        PSP_WARN("close-up: hide call at rva 0x%X not as expected; left alone", kHideCallRva);
}

void fade_report() noexcept
{
    PSP_INFO("fade: alpha requests kept opaque %llu",
             static_cast<unsigned long long>(g_alpha_kept.load()));
    PSP_INFO("fade: ramp calls %llu, in photo mode %llu, people %llu, kept %llu, others below 255 %llu (last type 0x%02X)",
             static_cast<unsigned long long>(g_calls.load()),
             static_cast<unsigned long long>(g_live_calls.load()),
             static_cast<unsigned long long>(g_person_calls.load()),
             static_cast<unsigned long long>(g_kept.load()),
             static_cast<unsigned long long>(g_dropped.load()), g_last_type.load());
}

bool fade_install() noexcept
{
    const bool alpha = core::hook("entity alpha setter", kSetAlphaRva, &set_alpha_detour,
                                  &g_set_alpha_orig, kSetAlphaBytes);
    const bool ramp = core::hook("person fade ramp", kRampRva, &ramp_detour, &g_ramp_orig, kRampBytes);
    return alpha && ramp;
}

} // namespace game
