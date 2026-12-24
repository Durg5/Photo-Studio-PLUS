#include "game/ped_probe.hpp"

#include "core/image.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"

#include <vise_game.hpp>

#include <windows.h>

#include <array>
#include <atomic>
#include <cstring>

namespace game {

namespace {

// object* lookup(const handle*): handle to entity object, no interface query (05g).
constexpr uint32_t kHandleToObjectRva = 0x00D3'6970;
constexpr std::array<uint8_t, 16> kHandleToObjectBytes = {0x48, 0x83, 0xEC, 0x38, 0x48, 0x8B,
                                                          0x01, 0x48, 0x8B, 0x49, 0x08, 0x48,
                                                          0x89, 0x44, 0x24, 0x28};
using HandleToObjectFn = void*(const vise::NativeHandle* handle);

// The window logged around the alpha byte at +0x90.
constexpr uint32_t kWindowOffset = 0x80;
constexpr size_t kWindowSize = 0x30;

std::atomic<uintptr_t> g_ped{0};

void log_window(const char* tag, uintptr_t ped) noexcept
{
    uint8_t bytes[kWindowSize] = {};
    if (!core::guarded_copy(bytes, ped + kWindowOffset, sizeof bytes))
        return;
    char hex[kWindowSize * 3 + 1] = {};
    for (size_t i = 0; i < kWindowSize; ++i)
        wsprintfA(hex + i * 3, "%02X ", bytes[i]);
    PSP_DEBUG("%s: +%X.. %s (alpha +90 = %u)", tag, kWindowOffset, hex, bytes[0x10]);
}

} // namespace

void ped_probe_tick(const vise::Host& host) noexcept
{
    static uint32_t frame = 0;
    static bool checked = false, usable = false;
    if (++frame % 60 != 1)
        return;
    if (!checked) {
        checked = true;
        usable = core::image_matches(kHandleToObjectRva, kHandleToObjectBytes);
        if (!usable)
            PSP_WARN("ped probe: handle lookup bytes differ; probe off");
    }
    if (!usable)
        return;
    const vise::NativeHandle h = vise::game::Player::local(host).ped_handle();
    if (!h.valid())
        return;
    auto* fn = reinterpret_cast<HandleToObjectFn*>(core::image().at(kHandleToObjectRva));
    const auto ped = reinterpret_cast<uintptr_t>(fn(&h));
    if (!ped || ped == g_ped.load(std::memory_order_relaxed))
        return;
    g_ped.store(ped, std::memory_order_release);
    const auto vt = core::read<uintptr_t>(ped);
    const uintptr_t base = core::image().base;
    PSP_DEBUG("ped probe: player object 0x%llX vtable 0x%llX (rva 0x%llX), handle %016llX %016llX",
             static_cast<unsigned long long>(ped), static_cast<unsigned long long>(vt ? *vt : 0),
             static_cast<unsigned long long>(vt && *vt > base ? *vt - base : 0),
             static_cast<unsigned long long>(h.lo), static_cast<unsigned long long>(h.hi));
    log_window("ped probe", ped);
}

void ped_probe_camera_frame() noexcept
{
    const uintptr_t ped = g_ped.load(std::memory_order_acquire);
    if (!ped || !core::log_debug())
        return;
    static uint64_t last_ms = 0;
    const uint64_t now = GetTickCount64();
    if (now - last_ms < 250)
        return;
    last_ms = now;
    static uint8_t last[kWindowSize] = {};
    static bool have = false;
    uint8_t bytes[kWindowSize] = {};
    if (!core::guarded_copy(bytes, ped + kWindowOffset, sizeof bytes))
        return;
    if (have && std::memcmp(bytes, last, sizeof bytes) == 0)
        return;
    have = true;
    std::memcpy(last, bytes, sizeof bytes);
    log_window("ped probe (photo mode)", ped);
}

} // namespace game
