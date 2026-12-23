#include "input/pad_mask.hpp"

#include "core/hooks.hpp"
#include "core/image.hpp"
#include "core/log.hpp"
#include "game/resolve.hpp"
#include "game/sites.hpp"

#include <windows.h>

#include <xinput.h>

#include <atomic>
#include <cmath>
#include <intrin.h>

namespace input {
namespace {

// Physical inputs, as bits: the XInput buttons, then the analog ones.
// Both stick clicks at once: a keyboard binding can press the two with one key.
constexpr uint32_t kBothSticks = XINPUT_GAMEPAD_LEFT_THUMB | XINPUT_GAMEPAD_RIGHT_THUMB;
constexpr uint32_t kLT = kInLT, kRT = kInRT, kLStick = kInLStick, kRStick = kInRStick;

using ToBindingFn = uint64_t (*)(void* map, uint8_t* out, uint32_t control);
using ReadFn = float (*)(uint32_t pad, uint32_t control);

ReadFn g_read = nullptr;

// Controls seen resolving, so a press can be matched to them.
struct Seen {
    std::atomic<uint32_t> id{0}; // 0 = empty (control id 0 is not tracked)
    std::atomic<uint32_t> binding{0xFFFFFFFFu};
    std::atomic<uint32_t> kind{0};
};
constexpr size_t kSeenCap = 2048;
Seen g_seen[kSeenCap];
std::atomic<uint32_t> g_seen_count{0};

// Physical inputs each binding belongs to, as learned.
std::atomic<uint32_t> g_binding_inputs[65536];

std::atomic<uint32_t> g_hide{0};
// When the camera last ran: photo mode closing stops the frames, and with them the mask.
std::atomic<uint64_t> g_last_frame{0};
std::atomic<uint64_t> g_masked_calls{0};
thread_local bool t_bypass = false;
bool g_ready = false;

void remember(uint32_t id, uint32_t binding, uint32_t kind) noexcept
{
    size_t i = (id * 2654435761u) & (kSeenCap - 1);
    for (size_t n = 0; n < kSeenCap; ++n, i = (i + 1) & (kSeenCap - 1)) {
        uint32_t cur = g_seen[i].id.load(std::memory_order_acquire);
        if (cur == id)
            break;
        if (cur == 0) {
            if (g_seen[i].id.compare_exchange_strong(cur, id, std::memory_order_acq_rel)) {
                g_seen_count.fetch_add(1, std::memory_order_relaxed);
                break;
            }
            if (cur == id)
                break;
        }
    }
    if (g_seen[i].id.load(std::memory_order_relaxed) == id) {
        g_seen[i].binding.store(binding, std::memory_order_relaxed);
        g_seen[i].kind.store(kind, std::memory_order_relaxed);
    }
}

ToBindingFn g_orig = nullptr;

uint64_t detour(void* map, uint8_t* out, uint32_t control)
{
    const uint64_t r = g_orig(map, out, control);
    if (!out || control == 0)
        return r;
    const uint32_t binding = static_cast<uint32_t>(out[0]) | (static_cast<uint32_t>(out[1]) << 8);
    const uint32_t kind = out[2];
    remember(control, binding, kind);
    const uint32_t hide = g_hide.load(std::memory_order_relaxed);
    if (!t_bypass && hide &&
        GetTickCount64() - g_last_frame.load(std::memory_order_relaxed) < 300 &&
        ((hide & kHideAll) || (g_binding_inputs[binding].load(std::memory_order_relaxed) & hide))) {
        out[0] = out[1] = out[2] = 0;
        g_masked_calls.fetch_add(1, std::memory_order_relaxed);
    }
    return r;
}

const char* input_name(uint32_t bit) noexcept
{
    switch (bit) {
    case XINPUT_GAMEPAD_DPAD_UP: return "d-pad up";
    case XINPUT_GAMEPAD_DPAD_DOWN: return "d-pad down";
    case XINPUT_GAMEPAD_DPAD_LEFT: return "d-pad left";
    case XINPUT_GAMEPAD_DPAD_RIGHT: return "d-pad right";
    case XINPUT_GAMEPAD_START: return "menu";
    case XINPUT_GAMEPAD_BACK: return "view";
    case XINPUT_GAMEPAD_LEFT_THUMB: return "L3";
    case XINPUT_GAMEPAD_RIGHT_THUMB: return "R3";
    case XINPUT_GAMEPAD_LEFT_SHOULDER: return "LB";
    case XINPUT_GAMEPAD_RIGHT_SHOULDER: return "RB";
    case XINPUT_GAMEPAD_A: return "A";
    case XINPUT_GAMEPAD_B: return "B";
    case XINPUT_GAMEPAD_X: return "X";
    case XINPUT_GAMEPAD_Y: return "Y";
    case kBothSticks: return "L3+R3";
    case kLT: return "LT";
    case kRT: return "RT";
    case kLStick: return "left stick";
    case kRStick: return "right stick";
    default: return "?";
    }
}

float read_control(uint32_t control) noexcept
{
    float v = 0.0f;
    __try {
        v = g_read(0, control);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        v = 0.0f;
    }
    return v;
}

// Matches a fresh input to the controls that read non-zero now. False when none does yet;
// `last_try` logs that.
bool learn(uint32_t bit, bool last_try) noexcept
{
    t_bypass = true;
    int matched = 0;
    for (size_t i = 0; i < kSeenCap; ++i) {
        const uint32_t id = g_seen[i].id.load(std::memory_order_acquire);
        if (id == 0)
            continue;
        const float v = read_control(id);
        if (!(std::fabs(v) > 0.5f))
            continue;
        const uint32_t binding = g_seen[i].binding.load(std::memory_order_relaxed);
        if (binding > 0xFFFF)
            continue;
        ++matched;
        const uint32_t before = g_binding_inputs[binding].fetch_or(bit, std::memory_order_relaxed);
        if ((before & bit) != bit)
            PSP_DEBUG("pad: %s -> control 0x%08X binding %u kind %u (%.2f)", input_name(bit), id,
                     binding, g_seen[i].kind.load(std::memory_order_relaxed), v);
    }
    t_bypass = false;
    static uint32_t reported = 0;
    if (matched == 0 && last_try && !(reported & bit)) {
        reported |= bit;
        PSP_DEBUG("pad: %s pressed, no control read it (%u controls known)", input_name(bit),
                 g_seen_count.load(std::memory_order_relaxed));
    }
    return matched != 0;
}

uint32_t analog_bits(const Pad& p) noexcept
{
    uint32_t b = 0;
    if (p.lt > 0.6f) b |= kLT;
    if (p.rt > 0.6f) b |= kRT;
    if (p.lx * p.lx + p.ly * p.ly > 0.49f) b |= kLStick;
    if (p.rx * p.rx + p.ry * p.ry > 0.49f) b |= kRStick;
    return b;
}

uint32_t g_prev_analog = 0;
// The press being matched. The game's control layer runs after its controller update, so a
// press can be seen here a frame before any control reads it: try a few frames.
constexpr int kLearnTries = 4;
uint32_t g_learning = 0;
int g_learn_tries = 0;
bool g_prev_mask = false;
ULONGLONG g_next_report = 0;

} // namespace

bool pad_mask_install() noexcept
{
    if (!core::image_matches(game::sites::kControlRead.rva, game::sites::kControlRead.expected)) {
        PSP_WARN("pad: control read does not match this build; Studio buttons stay visible to the game");
        return false;
    }
    g_read = reinterpret_cast<ReadFn>(core::image().at(game::sites::kControlRead.rva));
    const auto& s = game::sites::kControlToBinding;
    if (!core::hook(s.name, s.rva, &detour, &g_orig, s.expected))
        return false;
    g_ready = true;
    return true;
}

void pad_mask_frame(const Pad& pad, uint32_t hide) noexcept
{
    if (!g_ready)
        return;
    g_last_frame.store(GetTickCount64(), std::memory_order_relaxed);
    g_hide.store(hide, std::memory_order_relaxed);
    const bool mask = hide != 0;
    if (mask != g_prev_mask) {
        PSP_INFO("pad: Studio controls %s the game", mask ? "hidden from" : "given back to");
        g_prev_mask = mask;
    }

    const uint32_t analog = analog_bits(pad);
    const uint32_t fresh = static_cast<uint32_t>(pad.pressed) | (analog & ~g_prev_analog);
    g_prev_analog = analog;
    // Learn only from a lone input: with anything else held, the controls reading
    // non-zero could belong to that other input instead.
    const uint32_t active = static_cast<uint32_t>(pad.held) | analog;
    // Only inputs the Studio can hide are worth learning. The others (A, B, X, Y,
    // start, back) are photo mode's own, and B or back can close photo mode: reading
    // every control from this thread while the screen and world are being handed back
    // is the last thing that should happen then.
    constexpr uint32_t kLearnable = kHideCamera | kHideDpad | kHideBumpers;
    const bool lone = active != 0 && ((active & (active - 1)) == 0 || active == kBothSticks);
    if (fresh && lone && (active & kLearnable)) {
        g_learning = active;
        g_learn_tries = kLearnTries;
    } else if (active != g_learning) {
        g_learning = 0;
    }
    if (g_learning != 0) {
        --g_learn_tries;
        if (learn(g_learning, g_learn_tries == 0) || g_learn_tries == 0)
            g_learning = 0;
    }

    const ULONGLONG now = GetTickCount64();
    if (mask && now >= g_next_report) {
        g_next_report = now + 5000;
        PSP_DEBUG("pad: %llu control reads hidden so far",
                 static_cast<unsigned long long>(g_masked_calls.load(std::memory_order_relaxed)));
    }
}

} // namespace input
