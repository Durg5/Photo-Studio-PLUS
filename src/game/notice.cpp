#include "game/notice.hpp"

#include "core/log.hpp"
#include "core/settings.hpp"

#include <windows.h>

#include <cstdint>
#include <optional>

namespace game {
namespace {

// VISE::_SET_UPDATE_REMINDER (recent VISE only): (on) -> on now. Without an argument it
// only answers.
constexpr uint64_t kReminder = 0x5649'5345'5550'4453;
constexpr uint64_t kReadableMs = 30'000;

std::optional<bool> reminder(const vise::Host& host, std::optional<bool> set) noexcept
{
    vise::NativeCall call;
    if (set)
        call.push_bool(*set);
    if (host.invoke_native(kReminder, call) != VISE_OK || call.ctx.return_count < 1)
        return std::nullopt;
    return static_cast<uint32_t>(call.ctx.returns[0]) != 0;
}

} // namespace

void notice_tick(const vise::Host& host) noexcept
{
    static uint64_t s_first = 0;
    static bool s_done = false, s_hidden = false;
    const uint64_t now = GetTickCount64();
    if (s_first == 0)
        s_first = now;
    const bool want = core::setting_on(core::Setting::HideNotice);
    if (s_hidden && !want) {
        s_hidden = false;
        s_done = false;
        if (reminder(host, true))
            PSP_INFO("notice: VISE's update notice is back on");
        return;
    }
    if (s_done || !want || now - s_first < kReadableMs)
        return;
    s_done = true; // once: a player who turns it on again keeps it
    const auto on = reminder(host, std::nullopt);
    if (!on || !*on)
        return; // an older VISE without the notice, or switched off already
    if (const auto after = reminder(host, false); after && !*after) {
        s_hidden = true;
        PSP_INFO("notice: VISE's update notice is off until the next start");
    }
}

} // namespace game
