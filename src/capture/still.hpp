#pragma once

// Tells when the picture on screen has stopped changing: photo mode's menu fades out, so
// "hidden" in the game's own state is not yet "gone from the image". No system dependency
// (tests/still_test.cpp runs it offline).

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace capture {

class StillPicture {
public:
    static constexpr int kCols = 64, kRows = 36;
    static constexpr int64_t kApart = 100 * 10'000; // compared pictures are 100 ms apart
    // A fading menu row changes its cells by far more than this; noise averaged over a cell
    // stays below it.
    static constexpr float kShare = 0.03f, kFloor = 0.004f;

    // One picture as cell brightness, with its time in 100 ns. True once it looks like the
    // one from at least 100 ms earlier.
    bool add(const std::vector<float>& cells, int64_t at)
    {
        const float peak = cells.empty() ? 0.0f : *std::max_element(cells.begin(), cells.end());
        if (!(peak > 0.002f)) { // the shutter's blackout is not the scene
            ref_.clear();
            return false;
        }
        if (ref_.size() != cells.size()) {
            ref_ = cells;
            ref_at_ = at;
            return false;
        }
        for (size_t i = 0; i < cells.size(); ++i)
            if (std::fabs(cells[i] - ref_[i]) > kFloor + kShare * std::max(cells[i], ref_[i])) {
                ref_ = cells;
                ref_at_ = at;
                return false;
            }
        return at - ref_at_ >= kApart;
    }

private:
    std::vector<float> ref_;
    int64_t ref_at_ = 0;
};

} // namespace capture
