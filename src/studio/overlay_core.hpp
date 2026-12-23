#pragma once

// The settings overlay's cursor and buttons, with no system dependency
// (tests/overlay_test.cpp runs it offline).

#include "core/settings_table.hpp"
#include "input/pad_core.hpp"

#include <cstdint>

namespace studio {

class OverlayNav {
public:
    static constexpr uint64_t kFirstRepeat = 400, kRepeat = 110; // ms, for a held direction

    struct Act {
        int change = 0;     // -1 or +1: one step of the row's setting
        bool reset = false; // back to its default
        bool close = false;
    };

    int row() const noexcept { return row_; }

    // Call when the overlay opens: what is held then is not meant for it.
    void open(const input::Pad& pad) noexcept
    {
        ignore_ = pad.held;
        dir_ = 0;
    }

    Act frame(const input::Pad& pad, uint64_t now) noexcept
    {
        namespace b = input::button;
        constexpr int kRows = static_cast<int>(core::kSettingCount);
        Act act;
        ignore_ = static_cast<uint16_t>(ignore_ & pad.held);
        const auto held = static_cast<uint16_t>(pad.held & ~ignore_);
        const auto pressed = static_cast<uint16_t>(pad.pressed & ~ignore_);

        if (pressed & (b::kB | b::kStart | b::kBack)) {
            act.close = true;
            return act;
        }
        if (pressed & (b::kLB | b::kRB))
            row_ = page_start((pressed & b::kRB) ? 1 : -1);
        if (pressed & b::kX)
            act.reset = true;

        // One direction at a time; the newest press wins and repeats while held.
        constexpr uint16_t kDirs = b::kUp | b::kDown | b::kLeft | b::kRight;
        uint16_t go = 0;
        if (const auto fresh = static_cast<uint16_t>(pressed & kDirs)) {
            go = dir_ = static_cast<uint16_t>(fresh & (~fresh + 1));
            next_ = now + kFirstRepeat;
        } else if (dir_ && !(held & dir_)) {
            dir_ = 0;
        } else if (dir_ && now >= next_) {
            go = dir_;
            next_ = now + kRepeat;
        }
        if (go == b::kUp)
            row_ = (row_ + kRows - 1) % kRows;
        else if (go == b::kDown)
            row_ = (row_ + 1) % kRows;
        else if (go)
            act.change = go == b::kRight ? 1 : -1;

        if (pressed & b::kA)
            act.change = 1;
        return act;
    }

private:
    int page_start(int dir) const noexcept
    {
        constexpr int kPages = static_cast<int>(core::kPageCount);
        const int page = static_cast<int>(core::kSettings[static_cast<size_t>(row_)].page);
        const int want = (page + dir + kPages) % kPages;
        int i = 0;
        while (static_cast<int>(core::kSettings[static_cast<size_t>(i)].page) != want)
            ++i;
        return i;
    }

    int row_ = 0;
    uint16_t ignore_ = 0, dir_ = 0;
    uint64_t next_ = 0;
};

} // namespace studio
