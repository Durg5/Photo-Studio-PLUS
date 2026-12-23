#include "input/game_pad.hpp"

#include "core/hooks.hpp"
#include "core/image.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"
#include "game/sites.hpp"
#include "input/pad_core.hpp"

#include <windows.h>

#include <atomic>
#include <cstring>

namespace input {
namespace {

namespace layout = game::sites::pad;

using UpdateFn = void(void* self, uint32_t arg);
UpdateFn* g_orig = nullptr;

// Held only for a copy, on both sides, and never across a call into the game.
SRWLOCK g_lock = SRWLOCK_INIT;
PadFeed g_feeds[layout::kSlots];
PadGate g_gates[layout::kSlots]; // each used by the updating thread only
std::atomic<uint64_t> g_claimed_at{0};
std::atomic<bool> g_overlay_open{false};

std::atomic<bool> g_installed{false};
uintptr_t g_active_slot = 0; // i32: the controller slot the game plays with, below 0 = none yet

template <class T>
T field(const void* obj, uint32_t offset) noexcept
{
    T v;
    std::memcpy(&v, static_cast<const uint8_t*>(obj) + offset, sizeof v);
    return v;
}

// The update clears the buttons before it rebuilds them, so another thread must not read
// the object directly: the finished state is copied out here, on the updating thread.
void detour(void* self, uint32_t arg)
{
    g_orig(self, arg);
    const uint32_t slot = field<uint32_t>(self, layout::kSlot);
    if (slot >= layout::kSlots)
        return;
    RawPad raw;
    raw.connected = field<uint8_t>(self, layout::kConnected) != 0;
    raw.buttons = field<uint32_t>(self, layout::kButtons);
    raw.lt = field<float>(self, layout::kLeftTrigger);
    raw.rt = field<float>(self, layout::kRightTrigger);
    raw.lx = field<float>(self, layout::kRawSticks);
    raw.ly = -field<float>(self, layout::kRawSticks + 4); // the game keeps down = +y
    raw.rx = field<float>(self, layout::kRawSticks + 8);
    raw.ry = -field<float>(self, layout::kRawSticks + 12);
    const uint64_t now = GetTickCount64();
    AcquireSRWLockExclusive(&g_lock);
    g_feeds[slot].publish(raw, now);
    const PadGate::Hidden hide = g_gates[slot].hide(raw.buttons, g_overlay_open.load(std::memory_order_relaxed),
                                                   g_claimed_at.load(std::memory_order_relaxed), now);
    ReleaseSRWLockExclusive(&g_lock);
    auto* bytes = static_cast<uint8_t*>(self);
    const auto zero = [&](uint32_t offset) {
        constexpr float kRest = 0.0f;
        std::memcpy(bytes + offset, &kRest, sizeof kRest);
    };
    // Each button is a bit and an analog value; bits 0 and 1 are the triggers.
    if (hide.buttons) {
        const uint32_t left = raw.buttons & ~hide.buttons;
        std::memcpy(bytes + layout::kButtons, &left, sizeof left);
        for (uint32_t bit = 2; bit < 16; ++bit)
            if (hide.buttons & (1u << bit))
                zero(layout::kLeftTrigger + bit * 4);
    }
    if (hide.analog) {
        zero(layout::kLeftTrigger);
        zero(layout::kRightTrigger);
        for (uint32_t axis = 0; axis < 4; ++axis) {
            zero(layout::kSticks + axis * 4);
            zero(layout::kRawSticks + axis * 4);
        }
    }
}

} // namespace

bool game_pad_install() noexcept
{
    const auto& a = game::sites::kActivePad;
    uintptr_t target = 0;
    if (core::image_matches(a.rva, a.opcode))
        if (const auto disp = core::read<int32_t>(core::image().at(a.rva) + a.disp_offset))
            target = core::image().at(a.rva) + a.length + static_cast<intptr_t>(*disp);
    if (target != core::image().at(a.target)) {
        PSP_WARN("anchor '%s' does not resolve on this build; its feature is off", a.name);
        return false;
    }
    g_active_slot = target;
    const auto& s = game::sites::kPadUpdate;
    if (!core::hook(s.name, s.rva, &detour, &g_orig, s.expected))
        return false;
    g_installed.store(true, std::memory_order_release);
    return true;
}

void game_pad_overlay(bool open) noexcept
{
    g_overlay_open.store(open, std::memory_order_relaxed);
    g_claimed_at.store(GetTickCount64(), std::memory_order_relaxed);
}

Pad game_pad_take(GamePadStatus& status) noexcept
{
    status = {};
    status.installed = g_installed.load(std::memory_order_acquire);
    if (!status.installed)
        return {};
    const int active = core::read<int32_t>(g_active_slot).value_or(-1);
    const uint64_t now = GetTickCount64();
    AcquireSRWLockExclusive(&g_lock);
    int slot = active >= 0 && active < static_cast<int>(layout::kSlots) ? active : -1;
    for (int i = 0; slot < 0 && i < static_cast<int>(layout::kSlots); ++i)
        if (g_feeds[i].connected(now))
            slot = i;
    Pad pad;
    if (slot >= 0) {
        status.updating = g_feeds[slot].live(now);
        pad = g_feeds[slot].take(now);
    }
    ReleaseSRWLockExclusive(&g_lock);
    status.slot = slot;
    return pad;
}

} // namespace input
