#pragma once

#include <cmath>
#include <cstdint>
#include <optional>

namespace game {

// The exposure value to hold while photo mode is open. No system dependency.
//
// The game meters the picture, moves towards the result over time, and clamps it to a range it
// sets every frame. Both the value and the range are in stops. Narrowing the range to one value
// ends the adapting; what the game adds on purpose (`bias`) still moves that value.
class ExposureHold {
public:
    // Half the width of the held range: the game divides by the width elsewhere.
    static constexpr float kHalf = 0.001f;
    // Photo mode's camera can go unseen for a moment; the same value is used after that.
    static constexpr uint64_t kSameSessionMs = 1500;

    struct Range {
        float min, max;
    };

    // One frame with photo mode open. `shown` is the value on screen, `game` the game's range.
    std::optional<Range> frame(float shown, float bias, Range game, uint64_t now_ms) noexcept
    {
        if (!std::isfinite(bias))
            return std::nullopt;
        if (!held_ || now_ms - last_ms_ > kSameSessionMs) {
            held_ = false;
            // Outside the game's own range it is not an exposure value.
            if (!std::isfinite(shown) || !(game.min < game.max) || shown < game.min - 0.1f ||
                shown > game.max + 0.1f)
                return std::nullopt;
            value_ = shown;
            bias_ = bias;
            held_ = true;
        }
        last_ms_ = now_ms;
        const float v = value_ + (bias - bias_);
        return Range{v - kHalf, v + kHalf};
    }

    void release() noexcept { held_ = false; }
    bool held() const noexcept { return held_; }
    float value() const noexcept { return value_; }

private:
    bool held_ = false;
    float value_ = 0.0f, bias_ = 0.0f;
    uint64_t last_ms_ = 0;
};

} // namespace game
