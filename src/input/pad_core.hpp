#pragma once

// Controller logic with no system or game dependency (tests/pad_test.cpp runs it offline).

#include "input/pad.hpp"

#include <cmath>
#include <cstdint>

namespace input {

// What the game holds for one controller after its own input update. Buttons are in the
// game's bit order; sticks and triggers as delivered, before any dead zone, up = +y.
struct RawPad {
    bool connected = false;
    uint32_t buttons = 0;
    float lx = 0, ly = 0, rx = 0, ry = 0;
    float lt = 0, rt = 0;
};

// Button bits of input::Pad (the XInput order; pad.cpp checks them against the header).
namespace button {
inline constexpr uint16_t kUp = 0x0001, kDown = 0x0002, kLeft = 0x0004, kRight = 0x0008,
                          kStart = 0x0010, kBack = 0x0020, kL3 = 0x0040, kR3 = 0x0080,
                          kLB = 0x0100, kRB = 0x0200, kA = 0x1000, kB = 0x2000, kX = 0x4000,
                          kY = 0x8000;
} // namespace button

// Game bit n -> Pad bit. Bits 0 and 1 are the triggers, which Pad reports as analog.
inline constexpr uint16_t kFromGameBit[16] = {
    0,           0,           button::kLB, button::kRB,    button::kY,  button::kB,
    button::kA,  button::kX,  button::kBack, button::kL3,  button::kR3, button::kStart,
    button::kUp, button::kRight, button::kDown, button::kLeft};

constexpr uint16_t from_game_buttons(uint32_t bits) noexcept
{
    uint16_t out = 0;
    for (int i = 0; i < 16; ++i)
        if (bits & (1u << i))
            out = static_cast<uint16_t>(out | kFromGameBit[i]);
    return out;
}

// Removes the dead zone and rescales the rest to the full range. Not a number reads as rest.
inline float without_dead_zone(float v, float dead) noexcept
{
    const float a = std::fabs(v);
    if (!(a > dead))
        return 0.0f;
    const float out = (a - dead) / (1.0f - dead);
    return std::copysign(out > 1.0f ? 1.0f : out, v);
}

// The game's own stick dead zone, so the Studio camera reacts when the game would.
inline constexpr float kGameStickDead = 0.2f;
inline constexpr float kTriggerDead = 30.0f / 255.0f;

inline bool is_active(const Pad& p) noexcept
{
    return p.held != 0 || p.lx != 0 || p.ly != 0 || p.rx != 0 || p.ry != 0 || p.lt != 0 || p.rt != 0;
}

// Hands one controller from the game's input update (publish) to the camera frame (take).
// Presses are collected between two takes, so a tap shorter than a camera frame counts.
// The caller serialises access.
class PadFeed {
public:
    static constexpr uint64_t kStaleMs = 500; // no update for this long: nothing is held
    static constexpr uint64_t kGapMs = 300;   // no take for this long: old presses are dropped

    void publish(const RawPad& raw, uint64_t now) noexcept
    {
        Pad p;
        p.connected = raw.connected;
        if (raw.connected) {
            p.held = from_game_buttons(raw.buttons);
            p.lx = without_dead_zone(raw.lx, kGameStickDead);
            p.ly = without_dead_zone(raw.ly, kGameStickDead);
            p.rx = without_dead_zone(raw.rx, kGameStickDead);
            p.ry = without_dead_zone(raw.ry, kGameStickDead);
            p.lt = without_dead_zone(raw.lt < 0 ? 0 : raw.lt, kTriggerDead);
            p.rt = without_dead_zone(raw.rt < 0 ? 0 : raw.rt, kTriggerDead);
        }
        pressed_ = static_cast<uint16_t>(pressed_ | (p.held & ~state_.held));
        state_ = p;
        updated_ = now;
        ever_ = true;
    }

    bool live(uint64_t now) const noexcept { return ever_ && now - updated_ <= kStaleMs; }
    bool connected(uint64_t now) const noexcept { return live(now) && state_.connected; }

    Pad take(uint64_t now) noexcept
    {
        const bool gap = !taken_ || now - last_take_ > kGapMs;
        taken_ = true;
        last_take_ = now;
        const uint16_t pressed = gap ? uint16_t{0} : pressed_;
        pressed_ = 0;
        if (!connected(now))
            return {};
        Pad out = state_;
        out.pressed = pressed;
        // A tap that is already over is still held for this one frame, as combinations test it.
        out.held = static_cast<uint16_t>(out.held | pressed);
        return out;
    }

private:
    Pad state_{};
    uint16_t pressed_ = 0;
    uint64_t updated_ = 0, last_take_ = 0;
    bool ever_ = false, taken_ = false;
};

// Keeps the controller from the game while the settings overlay is open. In the game's bit
// order. A button that was hidden stays hidden until it is let go, or the game would take the
// rest of the press for a new one.
class PadGate {
public:
    static constexpr uint32_t kView = 1u << 8, kR3 = 1u << 10, kAll = 0xFFFFu;
    static constexpr uint64_t kClaimMs = 400; // no camera frame for this long: nothing is hidden

    struct Hidden {
        uint32_t buttons = 0;
        bool analog = false; // sticks and triggers too
    };

    // `down`: the buttons as the game has them. `open`: the overlay is up. `claimed_at`: when
    // photo mode's camera last ran.
    Hidden hide(uint32_t down, bool open, uint64_t claimed_at, uint64_t now) noexcept
    {
        const bool live = claimed_at != 0 && now - claimed_at <= kClaimMs;
        const uint32_t want = !live ? 0u : open ? kAll : (down & kR3) ? kView : 0u; // R3 + View opens it
        hidden_ = down & (hidden_ | want);
        return {hidden_, live && open};
    }

private:
    uint32_t hidden_ = 0;
};

// Chooses between the game's own input and the system controller API. The game's input is
// used unless it stays silent while the system API reports a controller being used; once the
// game's input has delivered anything it is kept for good (the game may be ignoring a
// controller on purpose, for example while an overlay is open).
class SourcePicker {
public:
    static constexpr int kSilentFrames = 12;

    bool needs_system(bool game_available) const noexcept { return !game_available || !proven_; }

    bool use_game(bool game_available, bool game_active, bool system_active) noexcept
    {
        if (!game_available)
            return false;
        if (game_active)
            proven_ = true;
        else if (!proven_ && system_active && silent_ < kSilentFrames)
            ++silent_;
        return proven_ || silent_ < kSilentFrames;
    }

private:
    bool proven_ = false;
    int silent_ = 0;
};

} // namespace input
