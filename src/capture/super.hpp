#pragma once

// Super resolution's join: frames of one view, each shifted a fraction of a pixel, placed on
// a finer grid. Pure CPU code with no game or capture dependencies (tested offline).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <execution>
#include <utility>
#include <vector>

namespace capture {

using UINT = unsigned int;

// Super resolution: several frames, each with the camera moved a fraction of a pixel and
// rendered without temporal history, are placed on a grid `factor` times finer and joined.
// Where each frame really landed is measured against the first one (a global sub-pixel
// shift), so the game's own jitter, the frame pacing and any sign convention of the camera
// offset do not matter.

// Runs `body(band, from, to)` over rows [from, to) on all cores. The bands are always the same, so
// sums made per band and added up in order do not depend on the computer.
constexpr size_t kBands = 24;
template <class Body>
void in_bands(UINT from, UINT to, const Body& body) noexcept
{
    std::array<size_t, kBands> bands{};
    for (size_t b = 0; b < kBands; ++b)
        bands[b] = b;
    const size_t rows = to > from ? to - from : 0;
    std::for_each(std::execution::par, bands.begin(), bands.end(), [&](size_t b) {
        const UINT y0 = from + static_cast<UINT>(rows * b / kBands);
        const UINT y1 = from + static_cast<UINT>(rows * (b + 1) / kBands);
        if (y0 < y1)
            body(b, y0, y1);
    });
}

constexpr size_t kSuperMaxPixels = 34'000'000; // ~8K: keeps the join under ~600 MB
constexpr float kLumClamp = 4.0f;

struct Super {
    uint32_t factor = 1;
    UINT w = 0, h = 0;          // source size
    UINT bw = 0, bh = 0;        // joined size
    std::vector<float> rgb;     // weighted sum, joined grid
    std::vector<float> weight;  // joined grid
    std::vector<float> sq;      // weighted sum of squared luminance (only when sized: motion map)
    std::vector<float> ref;     // luminance of the first frame
    std::vector<float> gx, gy;  // its gradients
    std::vector<float> lum;     // luminance of the current frame
    // Stills only: each frame's brightness is matched to the first one, block by block, as a
    // light that changes while the frames are taken would otherwise leave a fine grid.
    bool match = false;
    // Long exposures: part of the picture moves on its own (the world behind a followed car),
    // so the shift is looked for next to the camera offsets that were asked for (`asked`, the
    // latest last), and blocks that keep fitting count for more.
    bool agree = false;
    std::vector<std::pair<double, double>> asked;
    size_t asked_ref = 0;                   // how many had been asked for at the first frame
    std::vector<double> guess;              // running score of each delay and direction
    std::vector<float> trust;               // per block: how well it has fitted so far
    int guess_best = -1;
    double at_x = 0, at_y = 0;              // shift of the frame joined last
    std::vector<float> moving;              // 0 still .. 1 moving, screen size (long exposures)
    // The first frame, enlarged, is the base, and the frames add what differs from
    // it at the spot each sample really shows. A fine pixel's samples are never spread evenly
    // around it, which on a strong edge would show as a grid of dots.
    bool anchor = false;
    std::vector<float> base;                // the first frame, rgb
    UINT cw = 0, ch = 0;                    // blocks
    std::vector<float> cref, ccur, cgain;   // block means of the first and the current frame, gain
    std::vector<double> cmean;              // sum of the block means of the joined frames
    int joined = 0, skipped = 0;
    double spread_x0 = 1e9, spread_x1 = -1e9, spread_y0 = 1e9, spread_y1 = -1e9;
};

inline float sample_bilinear(const std::vector<float>& img, UINT w, UINT h, float x, float y) noexcept
{
    x = std::clamp(x, 0.0f, static_cast<float>(w) - 1.001f);
    y = std::clamp(y, 0.0f, static_cast<float>(h) - 1.001f);
    const UINT x0 = static_cast<UINT>(x), y0 = static_cast<UINT>(y);
    const float fx = x - x0, fy = y - y0;
    const float* r0 = img.data() + static_cast<size_t>(y0) * w + x0;
    const float* r1 = r0 + w;
    return (r0[0] * (1 - fx) + r0[1] * fx) * (1 - fy) + (r1[0] * (1 - fx) + r1[1] * fx) * fy;
}

inline float catmull(float t, float a, float b, float c, float d) noexcept
{
    return b + 0.5f * t * (c - a + t * (2 * a - 5 * b + 4 * c - d + t * (3 * (b - c) + d - a)));
}

// One row of the base picture read at (x - dx, y): x = i * step + from, for `count` values.
inline void base_row(const Super& s, double y, double from, double step, UINT count,
                     std::vector<float>& mix, std::vector<float>& out) noexcept
{
    const int w = static_cast<int>(s.w), h = static_cast<int>(s.h);
    const int y0 = static_cast<int>(std::floor(y));
    const float ty = static_cast<float>(y - y0);
    const float* r[4];
    for (int j = 0; j < 4; ++j)
        r[j] = s.base.data() + static_cast<size_t>(std::clamp(y0 - 1 + j, 0, h - 1)) * s.w * 3;
    mix.resize(static_cast<size_t>(s.w) * 3);
    for (size_t i = 0; i < mix.size(); ++i)
        mix[i] = catmull(ty, r[0][i], r[1][i], r[2][i], r[3][i]);
    out.resize(static_cast<size_t>(count) * 3);
    for (UINT i = 0; i < count; ++i) {
        const double x = from + i * step;
        const int x0 = static_cast<int>(std::floor(x));
        const float tx = static_cast<float>(x - x0);
        const float* m[4];
        for (int j = 0; j < 4; ++j)
            m[j] = mix.data() + static_cast<size_t>(std::clamp(x0 - 1 + j, 0, w - 1)) * 3;
        for (int c = 0; c < 3; ++c)
            out[static_cast<size_t>(i) * 3 + c] = catmull(tx, m[0][c], m[1][c], m[2][c], m[3][c]);
    }
}

// Global translation of `cur` against `ref` (Lucas-Kanade, a few Gauss-Newton steps) over
// the middle of the picture (a window's title bar and edges stay out of it). Returns false
// when the estimate is unusable. On success cur(x + d) ~ ref(x).
inline bool register_shift(const Super& s, double& dx, double& dy) noexcept
{
    const UINT x0 = s.w / 8, x1 = s.w - s.w / 8, y0 = s.h / 8, y1 = s.h - s.h / 8;
    dx = dy = 0;
    for (int it = 0; it < 6; ++it) {
        double a = 0, b = 0, c = 0, ex = 0, ey = 0;
        std::array<std::array<double, 5>, kBands> part{};
        in_bands(0, (y1 - y0 + 1) / 2, [&](size_t band, UINT from, UINT to) {
            std::array<double, 5> t{};
            for (UINT y = y0 + from * 2; y < y0 + to * 2; y += 2)
                for (UINT x = x0; x < x1; x += 2) {
                    const size_t i = static_cast<size_t>(y) * s.w + x;
                    const float gxv = s.gx[i], gyv = s.gy[i];
                    const float r = sample_bilinear(s.lum, s.w, s.h, x + static_cast<float>(dx),
                                                    y + static_cast<float>(dy)) - s.ref[i];
                    t[0] += gxv * gxv;
                    t[1] += gxv * gyv;
                    t[2] += gyv * gyv;
                    t[3] += gxv * r;
                    t[4] += gyv * r;
                }
            part[band] = t;
        });
        for (const auto& t : part) {
            a += t[0];
            b += t[1];
            c += t[2];
            ex += t[3];
            ey += t[4];
        }
        const double det = a * c - b * b;
        if (!(det > 1e-9) || !(a > 0) || !(c > 0))
            return false;
        const double sx = -(c * ex - b * ey) / det;
        const double sy = -(a * ey - b * ex) / det;
        dx += sx;
        dy += sy;
        if (!std::isfinite(dx) || !std::isfinite(dy) || std::fabs(dx) > 3 || std::fabs(dy) > 3)
            return false;
        if (std::fabs(sx) < 0.002 && std::fabs(sy) < 0.002)
            break;
    }
    return true;
}

constexpr UINT kMatchBlock = 16;
constexpr float kMatchFloor = 0.004f; // keeps the ratio of two nearly black blocks near 1

// Mean colour of each block of the frame, with the frame moved back by its shift: a pixel
// across a block border is split between the two, so a still scene gives the same means
// whatever the shift.
template <class Px>
void block_means(Super& s, const Px& px, double dx, double dy) noexcept
{
    const auto split = [](UINT n, double d, UINT blocks, std::vector<UINT>& at, std::vector<float>& part) {
        at.resize(n);
        part.resize(n);
        for (UINT i = 0; i < n; ++i) {
            const double u = std::clamp(i - d, 0.0, static_cast<double>(n) - 1.0);
            const UINT b = std::min(static_cast<UINT>(u) / kMatchBlock, blocks - 1);
            const double over = u + 1.0 - static_cast<double>(b + 1) * kMatchBlock;
            at[i] = b;
            part[i] = b + 1 < blocks ? static_cast<float>(std::clamp(over, 0.0, 1.0)) : 0.0f;
        }
    };
    std::vector<UINT> bx, by;
    std::vector<float> px_over, py_over;
    split(s.w, dx, s.cw, bx, px_over);
    split(s.h, dy, s.ch, by, py_over);
    const size_t blocks = static_cast<size_t>(s.cw) * s.ch;
    s.ccur.assign(blocks * 3, 0.0f);
    // Every band has its own sums: two of them can touch the same block.
    struct Sums {
        UINT first = 0;
        std::vector<float> v; // rgb and area of whole rows of blocks
    };
    std::array<Sums, kBands> sums;
    in_bands(0, s.h, [&](size_t band, UINT from, UINT to) {
    Sums& mine = sums[band];
    mine.first = by[from];
    const UINT last = std::min(by[to - 1] + 1, s.ch - 1);
    mine.v.assign(static_cast<size_t>(last - mine.first + 1) * s.cw * 4, 0.0f);
    std::vector<float> row(static_cast<size_t>(s.cw) * 4);
    for (UINT y = from; y < to; ++y) {
        std::fill(row.begin(), row.end(), 0.0f);
        for (UINT x = 0; x < s.w; ++x) {
            float* a = row.data() + static_cast<size_t>(bx[x]) * 4;
            const float over = px_over[x], in = 1.0f - over;
            const float v[3] = {px(x, y, 0), px(x, y, 1), px(x, y, 2)};
            for (int c = 0; c < 3; ++c)
                a[c] += v[c] * in;
            a[3] += in;
            if (over > 0.0f) {
                for (int c = 0; c < 3; ++c)
                    a[4 + c] += v[c] * over;
                a[7] += over;
            }
        }
        for (int part = 0; part < 2; ++part) {
            const float share = part ? py_over[y] : 1.0f - py_over[y];
            if (share <= 0.0f)
                continue;
            float* o = mine.v.data() +
                       static_cast<size_t>(by[y] + static_cast<UINT>(part) - mine.first) * s.cw * 4;
            for (size_t k = 0; k < row.size(); ++k)
                o[k] += row[k] * share;
        }
    }
    });
    std::vector<float> area(blocks, 0.0f);
    for (const Sums& t : sums)
        for (size_t k = 0; k < t.v.size() / 4; ++k) {
            const size_t b = static_cast<size_t>(t.first) * s.cw + k;
            for (int c = 0; c < 3; ++c)
                s.ccur[b * 3 + c] += t.v[k * 4 + c];
            area[b] += t.v[k * 4 + 3];
        }
    for (size_t b = 0; b < blocks; ++b)
        for (int c = 0; c < 3; ++c)
            s.ccur[b * 3 + c] = std::max(0.0f, s.ccur[b * 3 + c] / std::max(area[b], 1e-3f));
}

// Gain that brings the current frame to the first one's brightness. Returns how much the two
// differ on average.
inline double block_gains(Super& s) noexcept
{
    s.cgain.resize(s.ccur.size());
    double off = 0;
    for (size_t i = 0; i < s.ccur.size(); ++i) {
        const float g = (s.cref[i] + kMatchFloor) / (s.ccur[i] + kMatchFloor);
        s.cgain[i] = std::clamp(g, 1.0f / 64.0f, 64.0f);
        off += std::fabs(s.cgain[i] - 1.0f);
    }
    return off / static_cast<double>(std::max<size_t>(1, s.cgain.size()));
}

// Block values blended smoothly at position (x, y) of the source picture.
inline void block_at(const std::vector<float>& v, UINT cw, UINT ch, float x, float y, float out[3]) noexcept
{
    const float bx = std::clamp((x + 0.5f) / kMatchBlock - 0.5f, 0.0f, static_cast<float>(cw - 1));
    const float by = std::clamp((y + 0.5f) / kMatchBlock - 0.5f, 0.0f, static_cast<float>(ch - 1));
    const UINT x0 = static_cast<UINT>(bx), y0 = static_cast<UINT>(by);
    const UINT x1 = std::min(x0 + 1, cw - 1), y1 = std::min(y0 + 1, ch - 1);
    const float fx = bx - x0, fy = by - y0;
    const float* a = v.data() + (static_cast<size_t>(y0) * cw + x0) * 3;
    const float* b = v.data() + (static_cast<size_t>(y0) * cw + x1) * 3;
    const float* c = v.data() + (static_cast<size_t>(y1) * cw + x0) * 3;
    const float* d = v.data() + (static_cast<size_t>(y1) * cw + x1) * 3;
    for (int k = 0; k < 3; ++k)
        out[k] = (a[k] * (1 - fx) + b[k] * fx) * (1 - fy) + (c[k] * (1 - fx) + d[k] * fx) * fy;
}

// Applies the gains to the luminance the shift is measured on.
inline void match_luminance(Super& s, const std::vector<float>& raw) noexcept
{
    in_bands(0, s.h, [&](size_t, UINT from, UINT to) {
    for (UINT y = from; y < to; ++y)
        for (UINT x = 0; x < s.w; ++x) {
            float g[3];
            block_at(s.cgain, s.cw, s.ch, static_cast<float>(x), static_cast<float>(y), g);
            const size_t i = static_cast<size_t>(y) * s.w + x;
            s.lum[i] = std::clamp(raw[i] * (0.2126f * g[0] + 0.7152f * g[1] + 0.0722f * g[2]), 0.0f,
                                  kLumClamp);
        }
    });
}

// Same, where part of the picture moves by itself. The camera offsets are known, but not how
// many frames later they show, so each delay (and direction) keeps a running score and the
// best one gives the start; from there the shift may settle by at most kAskedReach.
constexpr int kAskedDelays = 6;
constexpr double kAskedReach = 0.35;
constexpr UINT kTrustBlock = 16;
inline bool register_asked(Super& s, double& dx, double& dy) noexcept
{
    const UINT x0 = s.w / 16, x1 = s.w - s.w / 16, y0 = s.h / 16, y1 = s.h - s.h / 16;
    const UINT tw = s.w / kTrustBlock + 1, th = s.h / kTrustBlock + 1;
    if (s.trust.empty())
        s.trust.assign(static_cast<size_t>(tw) * th, 1.0f);
    if (s.guess.empty())
        s.guess.assign(kAskedDelays * 2 + 1, 0.0);
    const auto fit = [](float r, float level) { // 1 = fits, 0 = does not
        const float scale = 0.03f * level + 0.004f, q = r / scale;
        return 1.0f / (1.0f + q * q);
    };
    const auto textured = [&](size_t i) {
        return std::fabs(s.gx[i]) + std::fabs(s.gy[i]) >= 0.01f * s.ref[i] + 0.001f;
    };
    const auto trust_at = [&](UINT x, UINT y) {
        const float v = s.trust[static_cast<size_t>(y / kTrustBlock) * tw + x / kTrustBlock];
        return v * v;
    };
    const auto off_by = [&](UINT x, UINT y, size_t i, double tx, double ty) {
        return sample_bilinear(s.lum, s.w, s.h, x + static_cast<float>(tx), y + static_cast<float>(ty)) - s.ref[i];
    };
    // The last entry is "the camera did not move at all".
    const auto start = [&](int g) -> std::pair<double, double> {
        if (g >= kAskedDelays * 2)
            return {0.0, 0.0};
        const size_t delay = static_cast<size_t>(g / 2);
        const double sign = g % 2 ? -1.0 : 1.0;
        const auto at = [&](size_t n) {
            return n > delay ? s.asked[n - 1 - delay] : std::pair<double, double>{0.0, 0.0};
        };
        const auto now = at(s.asked.size()), then = at(s.asked_ref);
        return {sign * (now.first - then.first), sign * (now.second - then.second)};
    };
    const UINT step = s.w > 640 ? 5 : 2;
    int best = 0;
    std::array<double, kAskedDelays * 2 + 1> scores{};
    std::array<int, kAskedDelays * 2 + 1> which{};
    for (int g = 0; g < static_cast<int>(which.size()); ++g)
        which[g] = g;
    std::for_each(std::execution::par, which.begin(), which.end(), [&](int g) {
        const auto from = start(g);
        const double tx = from.first, ty = from.second;
        double score = 0, all = 0;
        for (UINT y = y0; y < y1; y += step)
            for (UINT x = x0; x < x1; x += step) {
                const size_t i = static_cast<size_t>(y) * s.w + x;
                if (!textured(i))
                    continue; // flat: fits everywhere
                const double wt = trust_at(x, y);
                score += wt * fit(off_by(x, y, i, tx, ty), s.ref[i]);
                all += wt;
            }
        scores[g] = all > 0 ? score / all : 0.0;
    });
    for (int g = 0; g < static_cast<int>(s.guess.size()); ++g) {
        s.guess[g] = s.guess[g] * 0.8 + scores[g];
        if (s.guess[g] > s.guess[best])
            best = g;
    }
    s.guess_best = best;
    const auto from = start(best);
    dx = from.first;
    dy = from.second;
    for (int it = 0; it < 12; ++it) {
        double a = 0, b = 0, c = 0, ex = 0, ey = 0;
        std::array<std::array<double, 5>, kBands> part{};
        in_bands(0, (y1 - y0 + 1) / 2, [&](size_t band, UINT first, UINT last) {
            std::array<double, 5> t{};
            for (UINT y = y0 + first * 2; y < y0 + last * 2; y += 2)
                for (UINT x = x0; x < x1; x += 2) {
                    const size_t i = static_cast<size_t>(y) * s.w + x;
                    const float gxv = s.gx[i], gyv = s.gy[i];
                    const float r = off_by(x, y, i, dx, dy);
                    const float f = fit(r, s.ref[i]);
                    const double wt = static_cast<double>(f) * f * trust_at(x, y);
                    t[0] += wt * gxv * gxv;
                    t[1] += wt * gxv * gyv;
                    t[2] += wt * gyv * gyv;
                    t[3] += wt * gxv * r;
                    t[4] += wt * gyv * r;
                }
            part[band] = t;
        });
        for (const auto& t : part) {
            a += t[0];
            b += t[1];
            c += t[2];
            ex += t[3];
            ey += t[4];
        }
        // Until the still blocks are known, stay close to what was asked for.
        const double hold = 10.0 / std::max(1, s.joined) * 0.5 * (a + c);
        a += hold;
        c += hold;
        ex += hold * (dx - from.first);
        ey += hold * (dy - from.second);
        const double det = a * c - b * b;
        if (!(det > 1e-12) || !(a > 0) || !(c > 0))
            return false;
        const double sx = -(c * ex - b * ey) / det, sy = -(a * ey - b * ex) / det;
        dx += sx;
        dy += sy;
        if (!std::isfinite(dx) || !std::isfinite(dy) || std::fabs(dx - from.first) > kAskedReach ||
            std::fabs(dy - from.second) > kAskedReach)
            return false;
        if (std::fabs(sx) < 0.002 && std::fabs(sy) < 0.002)
            break;
    }
    // Blocks that fit at this shift are still; the ones that do not count for less from now on.
    std::vector<float> fits(s.trust.size(), 0.0f), seen(s.trust.size(), 0.0f);
    for (UINT y = y0; y < y1; y += 2)
        for (UINT x = x0; x < x1; x += 2) {
            const size_t i = static_cast<size_t>(y) * s.w + x;
            if (!textured(i))
                continue;
            const size_t k = static_cast<size_t>(y / kTrustBlock) * tw + x / kTrustBlock;
            fits[k] += fit(off_by(x, y, i, dx, dy), s.ref[i]);
            seen[k] += 1.0f;
        }
    for (size_t k = 0; k < s.trust.size(); ++k)
        if (seen[k] > 0)
            s.trust[k] += (fits[k] / seen[k] - s.trust[k]) * 0.4f;
    return true;
}

// Adds one frame (half-float RGBA rows) to the joined grid. The first frame becomes the
// reference the others are measured against.
// `px(x, y, c)` returns channel c (0..2) of source pixel (x, y), linear.
template <class Px>
void super_add(Super& s, const Px& px) noexcept
{
    const size_t count = static_cast<size_t>(s.w) * s.h;
    s.lum.resize(count);
    in_bands(0, s.h, [&](size_t, UINT from, UINT to) {
    for (UINT y = from; y < to; ++y) {
        float* l = s.lum.data() + static_cast<size_t>(y) * s.w;
        for (UINT x = 0; x < s.w; ++x) {
            const float v = 0.2126f * px(x, y, 0) + 0.7152f * px(x, y, 1) + 0.0722f * px(x, y, 2);
            l[x] = std::clamp(v, 0.0f, kLumClamp);
        }
    }
    });
    double dx = 0, dy = 0;
    if (s.ref.empty()) {
        s.ref = s.lum;
        s.asked_ref = s.asked.size();
        s.gx.assign(count, 0.0f);
        s.gy.assign(count, 0.0f);
        for (UINT y = 1; y + 1 < s.h; ++y)
            for (UINT x = 1; x + 1 < s.w; ++x) {
                const size_t i = static_cast<size_t>(y) * s.w + x;
                s.gx[i] = 0.5f * (s.ref[i + 1] - s.ref[i - 1]);
                s.gy[i] = 0.5f * (s.ref[i + s.w] - s.ref[i - s.w]);
            }
        if (s.anchor) {
            s.base.resize(count * 3);
            for (UINT y = 0; y < s.h; ++y)
                for (UINT x = 0; x < s.w; ++x)
                    for (int c = 0; c < 3; ++c)
                        s.base[(static_cast<size_t>(y) * s.w + x) * 3 + c] = px(x, y, c);
        }
        if (s.match) {
            s.cw = std::max(1u, s.w / kMatchBlock);
            s.ch = std::max(1u, s.h / kMatchBlock);
            block_means(s, px, 0.0, 0.0);
            s.cref = s.ccur;
            s.cgain.assign(s.ccur.size(), 1.0f);
            s.cmean.assign(s.ccur.size(), 0.0);
        }
    } else {
        bool ok = s.agree ? register_asked(s, dx, dy) : register_shift(s, dx, dy);
        if (s.match) {
            block_means(s, px, ok ? dx : 0.0, ok ? dy : 0.0);
            // The light changed: measure the shift again with that taken out, as a change in
            // brightness looks like movement.
            if (block_gains(s) > 0.01 || !ok) {
                const std::vector<float> raw = s.lum;
                match_luminance(s, raw);
                ok = register_shift(s, dx, dy);
                if (ok) {
                    block_means(s, px, dx, dy);
                    block_gains(s);
                }
            }
        }
        if (!ok) {
            ++s.skipped;
            return;
        }
    }
    if (s.match)
        for (size_t i = 0; i < s.ccur.size(); ++i)
            s.cmean[i] += s.ccur[i];
    s.at_x = dx;
    s.at_y = dy;
    s.spread_x0 = std::min(s.spread_x0, dx);
    s.spread_x1 = std::max(s.spread_x1, dx);
    s.spread_y0 = std::min(s.spread_y0, dy);
    s.spread_y1 = std::max(s.spread_y1, dy);
    // Source pixel x shows what the reference shows at x - d; on the fine grid that is
    // ((x + 0.5 - d) * f - 0.5). Each sample is spread over its four nearest fine pixels.
    const float f = static_cast<float>(s.factor);
    const float ox = static_cast<float>(-dx * f) + 0.5f * f - 0.5f;
    const float oy = static_cast<float>(-dy * f) + 0.5f * f - 0.5f;
    // A screen row lands on two fine rows, and the next one starts at least two further on, so rows
    // never write to the same place.
    in_bands(0, s.h, [&](size_t, UINT from, UINT to) {
    std::vector<float> mix, at_base;
    for (UINT y = from; y < to; ++y) {
        const float v = y * f + oy;
        if (v < 0.0f || v >= static_cast<float>(s.bh - 1))
            continue;
        const UINT v0 = static_cast<UINT>(v);
        const float fv = v - v0;
        if (s.anchor)
            base_row(s, y - dy, -dx, 1.0, s.w, mix, at_base);
        for (UINT x = 0; x < s.w; ++x) {
            const float u = x * f + ox;
            if (u < 0.0f || u >= static_cast<float>(s.bw - 1))
                continue;
            const UINT u0 = static_cast<UINT>(u);
            const float fu = u - u0;
            float r = px(x, y, 0), g = px(x, y, 1), b = px(x, y, 2);
            if (s.match) {
                float m[3];
                block_at(s.cgain, s.cw, s.ch, x - static_cast<float>(dx), y - static_cast<float>(dy), m);
                r *= m[0];
                g *= m[1];
                b *= m[2];
            }
            if (s.anchor) {
                r -= at_base[static_cast<size_t>(x) * 3];
                g -= at_base[static_cast<size_t>(x) * 3 + 1];
                b -= at_base[static_cast<size_t>(x) * 3 + 2];
            }
            const float l = 0.2126f * r + 0.7152f * g + 0.0722f * b;
            const float wts[4] = {(1 - fu) * (1 - fv), fu * (1 - fv), (1 - fu) * fv, fu * fv};
            const size_t idx[4] = {static_cast<size_t>(v0) * s.bw + u0,
                                   static_cast<size_t>(v0) * s.bw + u0 + 1,
                                   static_cast<size_t>(v0 + 1) * s.bw + u0,
                                   static_cast<size_t>(v0 + 1) * s.bw + u0 + 1};
            for (int k = 0; k < 4; ++k) {
                float* o = s.rgb.data() + idx[k] * 3;
                o[0] += r * wts[k];
                o[1] += g * wts[k];
                o[2] += b * wts[k];
                s.weight[idx[k]] += wts[k];
                if (!s.sq.empty())
                    s.sq[idx[k]] += l * l * wts[k];
            }
        }
    }
    });
    ++s.joined;
}

// Long exposures joined on a base picture: how much the frames disagree around each screen
// pixel, against how much detail is there. A shifted sample of still detail differs a little
// from the base too, so the detail sets the scale. Also evens out fine pixels with few
// samples, which would otherwise show single frames as dots.
inline void find_motion(Super& s) noexcept
{
    const UINT w = s.w, h = s.h, F = s.factor;
    const size_t count = static_cast<size_t>(w) * h;
    std::vector<float> cell(count * 6, 0.0f), pool(count * 6);
    for (UINT y = 0; y < s.bh; ++y)
        for (UINT x = 0; x < s.bw; ++x) {
            const size_t i = static_cast<size_t>(y) * s.bw + x;
            float* c = cell.data() + (static_cast<size_t>(y / F) * w + x / F) * 6;
            for (int k = 0; k < 3; ++k)
                c[k] += s.rgb[i * 3 + k];
            c[3] += s.weight[i];
            c[4] += s.sq[i];
        }
    const auto lum_at = [&](int x, int y) {
        const float* b = s.base.data() + (static_cast<size_t>(std::clamp(y, 0, static_cast<int>(h) - 1)) * w +
                                          static_cast<size_t>(std::clamp(x, 0, static_cast<int>(w) - 1))) * 3;
        return 0.2126f * b[0] + 0.7152f * b[1] + 0.0722f * b[2];
    };
    const auto pooled = [&](const std::vector<float>& in, std::vector<float>& out, size_t n) {
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x) {
                float* o = out.data() + (static_cast<size_t>(y) * w + x) * n;
                std::fill(o, o + n, 0.0f);
                for (UINT yy = y ? y - 1 : 0; yy <= std::min(y + 1, h - 1); ++yy)
                    for (UINT xx = x ? x - 1 : 0; xx <= std::min(x + 1, w - 1); ++xx)
                        for (size_t k = 0; k < n; ++k)
                            o[k] += in[(static_cast<size_t>(yy) * w + xx) * n + k];
            }
    };
    pooled(cell, pool, 6);
    std::vector<float> raw(count);
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x) {
            const size_t i = static_cast<size_t>(y) * w + x;
            const float* p = pool.data() + i * 6;
            const float wt = std::max(p[3], 1e-3f);
            const float mean = (0.2126f * p[0] + 0.7152f * p[1] + 0.0722f * p[2]) / wt;
            const float off = std::sqrt(std::max(0.0f, p[4] / wt - mean * mean));
            float a = 0, b = 0;
            for (int j = -2; j <= 2; ++j)
                for (int k = -2; k <= 2; ++k) {
                    const float l = lum_at(static_cast<int>(x) + k, static_cast<int>(y) + j);
                    a += l;
                    b += l * l;
                }
            a /= 25;
            const float detail = std::sqrt(std::max(0.0f, b / 25 - a * a));
            const float motion = std::clamp((off / (detail + 0.02f * a + 0.002f) - 0.30f) / 0.30f, 0.0f, 1.0f);
            const float flat = 1.0f - std::clamp((detail / (a + 0.01f) - 0.01f) / 0.02f, 0.0f, 1.0f);
            raw[i] = std::max(motion, flat);
        }
    if (s.skipped > s.joined) // too little lined up to call anything still
        std::fill(raw.begin(), raw.end(), 1.0f);
    s.moving.resize(count);
    pooled(raw, s.moving, 1);
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x) {
            const float n = static_cast<float>((x && x + 1 < w ? 3 : 2) * (y && y + 1 < h ? 3 : 2));
            s.moving[static_cast<size_t>(y) * w + x] /= n;
        }
    constexpr float kLean = 0.35f;
    for (UINT y = 0; y < s.bh; ++y)
        for (UINT x = 0; x < s.bw; ++x) {
            const size_t i = static_cast<size_t>(y) * s.bw + x;
            const float* p = pool.data() + (static_cast<size_t>(y / F) * w + x / F) * 6;
            const float share = kLean / std::max(p[3], 1e-3f);
            for (int k = 0; k < 3; ++k)
                s.rgb[i * 3 + k] += p[k] * share;
            s.weight[i] += kLean;
        }
}

// Turns the joined grid into a plain sum of `n` frames on the fine grid (the format the rest
// of the capture expects). Fine pixels no frame reached are filled from the plain average.
inline void super_finish(Super& s, std::vector<float>& sum, int n) noexcept
{
    const float inv_n = 1.0f / static_cast<float>(n);
    const float fill_weight = 0.05f;
    const float f = static_cast<float>(s.factor);
    const UINT F = s.factor;
    std::vector<float> out(static_cast<size_t>(s.bw) * s.bh * 3);
    std::vector<float> fills(static_cast<size_t>(s.bw) * s.bh);
    if (s.anchor && !s.sq.empty())
        find_motion(s);
    if (s.anchor) { // back from differences to the picture itself
        std::vector<float> mix, row;
        for (UINT y = 0; y < s.bh; ++y) {
            base_row(s, (y + 0.5) / F - 0.5, 0.5 / F - 0.5, 1.0 / F, s.bw, mix, row);
            const size_t at = static_cast<size_t>(y) * s.bw;
            for (UINT x = 0; x < s.bw; ++x)
                for (int c = 0; c < 3; ++c) {
                    float& v = s.rgb[(at + x) * 3 + c];
                    const float wt = s.weight[at + x];
                    v = std::max(0.0f, v + row[static_cast<size_t>(x) * 3 + c] * wt);
                }
        }
    }
    std::vector<float> chan(static_cast<size_t>(s.w) * s.h);
    // Matched frames carry the first frame's light; this takes them to the average's.
    std::vector<float> light;
    if (s.match && s.joined > 0) {
        light.resize(s.cref.size());
        for (size_t i = 0; i < light.size(); ++i)
            light[i] = (static_cast<float>(s.cmean[i] / s.joined) + kMatchFloor) / (s.cref[i] + kMatchFloor);
    }
    for (int c = 0; c < 3; ++c) {
        for (size_t i = 0; i < chan.size(); ++i)
            chan[i] = sum[i * 3 + c] * inv_n;
        // Per position inside a source pixel (F x F phases): the joined picture's sum and
        // the plain average's sum over the whole frame.
        std::vector<double> got(static_cast<size_t>(F) * F, 0.0), want(static_cast<size_t>(F) * F, 0.0);
        for (UINT y = 0; y < s.bh; ++y)
            for (UINT x = 0; x < s.bw; ++x) {
                const size_t i = static_cast<size_t>(y) * s.bw + x;
                const float fill = sample_bilinear(chan, s.w, s.h, (x + 0.5f) / f - 0.5f,
                                                   (y + 0.5f) / f - 0.5f);
                fills[i] = fill;
                float lit[3] = {1.0f, 1.0f, 1.0f};
                if (!light.empty())
                    block_at(light, s.cw, s.ch, (x + 0.5f) / f - 0.5f, (y + 0.5f) / f - 0.5f, lit);
                const float v = (s.rgb[i * 3 + c] * lit[c] + fill * fill_weight) / (s.weight[i] + fill_weight);
                out[i * 3 + c] = v;
                const size_t ph = static_cast<size_t>(y % F) * F + x % F;
                got[ph] += v;
                want[ph] += fill;
            }
        // Flat-field: the sub-pixel positions are never covered perfectly evenly, which
        // leaves a faint grid of slightly darker dots every F pixels. Each phase is scaled
        // so its average brightness matches the plain average's.
        std::vector<float> gain(static_cast<size_t>(F) * F, 1.0f);
        for (size_t ph = 0; ph < gain.size(); ++ph)
            if (got[ph] > 1e-9 && want[ph] > 1e-9)
                gain[ph] = static_cast<float>(std::clamp(want[ph] / got[ph], 0.8, 1.25));
        for (UINT y = 0; y < s.bh; ++y)
            for (UINT x = 0; x < s.bw; ++x) {
                const size_t i = static_cast<size_t>(y) * s.bw + x;
                out[i * 3 + c] *= gain[static_cast<size_t>(y % F) * F + x % F] * static_cast<float>(n);
            }
    }
    sum.swap(out);
}

// Enlarges a plain sum of frames at screen size to the joined size (Catmull-Rom), for
// pictures whose frames are not joined one by one (long exposures).
inline void super_enlarge(const Super& s, std::vector<float>& sum) noexcept
{
    const float f = static_cast<float>(s.factor);
    std::vector<float> out(static_cast<size_t>(s.bw) * s.bh * 3);
    const auto at = [&](int x, int y, int c) {
        x = std::clamp(x, 0, static_cast<int>(s.w) - 1);
        y = std::clamp(y, 0, static_cast<int>(s.h) - 1);
        return sum[(static_cast<size_t>(y) * s.w + static_cast<size_t>(x)) * 3 + c];
    };
    for (UINT y = 0; y < s.bh; ++y) {
        const float sy = (y + 0.5f) / f - 0.5f;
        const int y0 = static_cast<int>(std::floor(sy));
        const float ty = sy - y0;
        for (UINT x = 0; x < s.bw; ++x) {
            const float sx = (x + 0.5f) / f - 0.5f;
            const int x0 = static_cast<int>(std::floor(sx));
            const float tx = sx - x0;
            for (int c = 0; c < 3; ++c) {
                float col[4];
                for (int j = 0; j < 4; ++j)
                    col[j] = catmull(tx, at(x0 - 1, y0 - 1 + j, c), at(x0, y0 - 1 + j, c),
                                     at(x0 + 1, y0 - 1 + j, c), at(x0 + 2, y0 - 1 + j, c));
                out[(static_cast<size_t>(y) * s.bw + x) * 3 + c] =
                    std::max(0.0f, catmull(ty, col[0], col[1], col[2], col[3]));
            }
        }
    }
    sum.swap(out);
}

// A long exposure: where the picture stands still (a followed car, the ground under a locked
// camera) the joined picture keeps its detail; where it moves, or has no detail to gain, the
// enlarged average is used, as the joined one shows a different slice of time per pixel
// there. `joined` and `enlarged` are both on the fine grid; the result goes to `joined`.
// Returns the share of pixels taken from the joined picture.
inline double super_blend_motion(const Super& s, std::vector<float>& joined,
                                 const std::vector<float>& enlarged) noexcept
{
    if (s.moving.empty())
        return 0.0;
    const float f = static_cast<float>(s.factor);
    size_t still = 0;
    for (UINT y = 0; y < s.bh; ++y)
        for (UINT x = 0; x < s.bw; ++x) {
            const float t = sample_bilinear(s.moving, s.w, s.h, (x + 0.5f) / f - 0.5f, (y + 0.5f) / f - 0.5f);
            still += t < 0.5f;
            const size_t k = (static_cast<size_t>(y) * s.bw + x) * 3;
            for (int c = 0; c < 3; ++c)
                joined[k + c] += (enlarged[k + c] - joined[k + c]) * t;
        }
    return static_cast<double>(still) / static_cast<double>(s.weight.size());
}

// One plane blurred with a symmetric kernel (k[0] is the middle), rows then columns.
inline void blur_plane(const std::vector<float>& in, std::vector<float>& tmp, std::vector<float>& out,
                       UINT w, UINT h, const std::vector<float>& k) noexcept
{
    const int r = static_cast<int>(k.size()) - 1;
    const int iw = static_cast<int>(w), ih = static_cast<int>(h);
    std::vector<float> line(static_cast<size_t>(w) + 2 * static_cast<size_t>(r));
    for (int y = 0; y < ih; ++y) {
        const float* src = in.data() + static_cast<size_t>(y) * w;
        for (int x = -r; x < iw + r; ++x)
            line[static_cast<size_t>(x + r)] = src[std::clamp(x, 0, iw - 1)];
        const float* l = line.data() + r;
        float* dst = tmp.data() + static_cast<size_t>(y) * w;
        for (int x = 0; x < iw; ++x)
            dst[x] = l[x] * k[0];
        for (int i = 1; i <= r; ++i) {
            const float kv = k[static_cast<size_t>(i)];
            for (int x = 0; x < iw; ++x)
                dst[x] += (l[x - i] + l[x + i]) * kv;
        }
    }
    for (int y = 0; y < ih; ++y) {
        const float* mid = tmp.data() + static_cast<size_t>(y) * w;
        float* dst = out.data() + static_cast<size_t>(y) * w;
        for (int x = 0; x < iw; ++x)
            dst[x] = mid[x] * k[0];
        for (int i = 1; i <= r; ++i) {
            const float kv = k[static_cast<size_t>(i)];
            const float* up = tmp.data() + static_cast<size_t>(std::max(0, y - i)) * w;
            const float* dn = tmp.data() + static_cast<size_t>(std::min(ih - 1, y + i)) * w;
            for (int x = 0; x < iw; ++x)
                dst[x] += (up[x] + dn[x]) * kv;
        }
    }
}

// The blur a joined picture carries, on the fine grid: the screen pixel's own box, the
// spread between the four nearest fine pixels (not with a base picture, which is read at the
// exact spot), and a little softness of the frames.
inline std::vector<float> join_blur(UINT factor, bool spread) noexcept
{
    const int f = static_cast<int>(factor), sub = 16, r = f + 2, n = 2 * r * sub + 1;
    const double sigma = 0.25 * f * sub;
    std::vector<double> v(static_cast<size_t>(n), 0.0);
    // Box (screen pixel) with tent (join), sampled finely; then the Gaussian while binning.
    for (int i = 0; i < n; ++i) {
        const double at = i - r * sub;
        double acc = 0;
        const int reach = spread ? sub : 0;
        for (int j = -reach; j <= reach; ++j)
            if (std::fabs(at - j) <= 0.5 * f * sub)
                acc += 1.0 - std::fabs(static_cast<double>(j)) / sub;
        v[static_cast<size_t>(i)] = acc;
    }
    std::vector<float> k(static_cast<size_t>(r) + 1);
    double total = 0;
    for (int i = 0; i <= r; ++i) {
        double acc = 0;
        for (int j = 0; j < n; ++j) {
            const double d = (j - r * sub) - i * sub;
            acc += v[static_cast<size_t>(j)] * std::exp(-0.5 * d * d / (sigma * sigma));
        }
        k[static_cast<size_t>(i)] = static_cast<float>(acc);
        total += i ? 2 * acc : acc;
    }
    for (float& x : k)
        x = static_cast<float>(x / total);
    return k;
}

// Each source pixel covers `factor` x `factor` fine pixels, so even a perfect join is that
// box blurred. The blur is known, so it is undone rather than sharpened over: a few rounds
// of "blur the guess, add what is missing". The result may pass the brightest and darkest
// neighbour by a little only (no halos), and flat areas (sky, paint) are left alone.
// `amount` 0.6 came closest to the real scene offline, 1 nearly as close; more is crisper but
// starts to exaggerate. `sum` holds `n` summed frames on the fine grid.
inline void super_sharpen(const Super& s, std::vector<float>& sum, float amount) noexcept
{
    if (amount <= 0.0f || s.factor <= 1)
        return;
    const UINT w = s.bw, h = s.bh;
    const size_t count = static_cast<size_t>(w) * h;
    const std::vector<float> k = join_blur(s.factor, !s.anchor);
    constexpr int kRounds = 4;
    constexpr float kStep = 1.4f, kPast = 0.2f, kFull = 0.7f;
    const auto one = [&](int c) {
        std::vector<float> in(count), x, tmp(count), blur(count);
        for (size_t i = 0; i < count; ++i)
            in[i] = sum[i * 3 + c];
        x = in;
        for (int it = 0; it < kRounds; ++it) {
            blur_plane(x, tmp, blur, w, h, k);
            for (size_t i = 0; i < count; ++i)
                x[i] = std::max(0.0f, x[i] + kStep * (in[i] - blur[i]));
        }
        for (UINT y = 0; y < h; ++y) {
            const float* rows[3] = {in.data() + static_cast<size_t>(y ? y - 1 : 0) * w,
                                    in.data() + static_cast<size_t>(y) * w,
                                    in.data() + static_cast<size_t>(std::min(y + 1, h - 1)) * w};
            for (UINT px = 0; px < w; ++px) {
                const UINT xl = px ? px - 1 : 0, xr = std::min(px + 1, w - 1);
                float lo = rows[1][px], hi = lo;
                for (const float* row : rows)
                    for (const UINT xx : {xl, px, xr}) {
                        lo = std::min(lo, row[xx]);
                        hi = std::max(hi, row[xx]);
                    }
                const size_t i = static_cast<size_t>(y) * w + px;
                const float range = hi - lo;
                const float detail = std::clamp((range / (hi + 1e-6f) - 0.01f) / 0.03f, 0.0f, 1.0f);
                const float v = in[i] + amount * kFull * detail * (x[i] - in[i]);
                // Also only by a share of their own level: next to something bright, a dark
                // edge would otherwise be pushed to black.
                sum[i * 3 + c] = std::clamp(v, lo - std::min(kPast * range, 0.25f * lo),
                                            hi + std::min(kPast * range, 0.25f * hi));
            }
        }
    };
    for (int c = 0; c < 3; ++c) // one at a time: four planes instead of twelve
        one(c);
}

// A screen-size still is the average of frames up to half a pixel apart: smooth edges, but a
// pixel's width softer than one frame. This takes that softness back without passing the
// brightest or darkest neighbour, so edges stay smooth and get no halo.
inline void still_restore(std::vector<float>& sum, UINT w, UINT h) noexcept
{
    if (w < 3 || h < 3 || sum.size() != static_cast<size_t>(w) * h * 3)
        return;
    constexpr float kAmount = 0.10f;
    const std::vector<float> in = sum;
    const size_t stride = static_cast<size_t>(w) * 3;
    for (UINT y = 1; y + 1 < h; ++y)
        for (UINT x = 1; x + 1 < w; ++x)
            for (int c = 0; c < 3; ++c) {
                const size_t i = static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 3 + c;
                const float v = in[i], l = in[i - 3], r = in[i + 3], u = in[i - stride], d = in[i + stride];
                const float lo = std::min({v, l, r, u, d}), hi = std::max({v, l, r, u, d});
                sum[i] = std::clamp(v + kAmount * (4 * v - l - r - u - d), lo, hi);
            }
}

} // namespace capture
