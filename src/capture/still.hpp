#pragma once

// Tells when the picture on screen has stopped changing: photo mode's menu fades out, so
// "hidden" in the game's own state is not yet "gone from the image". No system dependency
// (tests/still_test.cpp runs it offline).

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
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

// Tells when the first picture in which the world moves is on the screen. A frame gets there a few
// passes after the world made it, so an exposure that keeps frames from the first pass on counts
// the framed moment several times, and it stands out as a sharp copy.
class PictureMoved {
public:
    // Pictures from before the release: how much they differ by themselves.
    void held(const std::vector<float>& cells)
    {
        if (ref_.size() == cells.size())
            noise_ = std::max(noise_, differs(cells));
        ref_ = cells;
    }
    bool moved(const std::vector<float>& cells) const
    {
        return ref_.size() == cells.size() && differs(cells) > 0.01f + 3.0f * noise_;
    }

private:
    // Mean difference, relative to the brightness, of the tenth of the cells that differ most.
    float differs(const std::vector<float>& cells) const
    {
        std::vector<float> d(cells.size());
        for (size_t i = 0; i < d.size(); ++i)
            d[i] = std::fabs(cells[i] - ref_[i]) / (0.02f + std::max(cells[i], ref_[i]));
        const size_t n = std::max<size_t>(1, d.size() / 10);
        std::nth_element(d.begin(), d.begin() + (n - 1), d.end(), std::greater<>());
        float sum = 0.0f;
        for (size_t i = 0; i < n; ++i)
            sum += d[i];
        return sum / static_cast<float>(n);
    }
    std::vector<float> ref_;
    float noise_ = 0.0f;
};

} // namespace capture
