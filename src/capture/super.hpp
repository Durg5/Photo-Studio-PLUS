#pragma once

// Super resolution's join: frames of one view, each shifted a fraction of a pixel, placed on
// a finer grid. Pure CPU code with no game or capture dependencies (tested offline).

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace capture {

using UINT = unsigned int;

// Super resolution: several frames, each with the camera moved a fraction of a pixel and
// rendered without temporal history, are placed on a grid `factor` times finer and joined.
// Where each frame really landed is measured against the first one (a global sub-pixel
// shift), so the game's own jitter, the frame pacing and any sign convention of the camera
// offset do not matter.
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

// Global translation of `cur` against `ref` (Lucas-Kanade, a few Gauss-Newton steps) over
// the middle of the picture (a window's title bar and edges stay out of it). Returns false
// when the estimate is unusable. On success cur(x + d) ~ ref(x).
inline bool register_shift(const Super& s, double& dx, double& dy) noexcept
{
    const UINT x0 = s.w / 8, x1 = s.w - s.w / 8, y0 = s.h / 8, y1 = s.h - s.h / 8;
    dx = dy = 0;
    for (int it = 0; it < 6; ++it) {
        double a = 0, b = 0, c = 0, ex = 0, ey = 0;
        for (UINT y = y0; y < y1; y += 2) {
            for (UINT x = x0; x < x1; x += 2) {
                const size_t i = static_cast<size_t>(y) * s.w + x;
                const float gxv = s.gx[i], gyv = s.gy[i];
                const float r = sample_bilinear(s.lum, s.w, s.h, x + static_cast<float>(dx),
                                                y + static_cast<float>(dy)) - s.ref[i];
                a += gxv * gxv;
                b += gxv * gyv;
                c += gyv * gyv;
                ex += gxv * r;
                ey += gyv * r;
            }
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

// Adds one frame (half-float RGBA rows) to the joined grid. The first frame becomes the
// reference the others are measured against.
// `px(x, y, c)` returns channel c (0..2) of source pixel (x, y), linear.
template <class Px>
void super_add(Super& s, const Px& px) noexcept
{
    const size_t count = static_cast<size_t>(s.w) * s.h;
    s.lum.resize(count);
    for (UINT y = 0; y < s.h; ++y) {
        float* l = s.lum.data() + static_cast<size_t>(y) * s.w;
        for (UINT x = 0; x < s.w; ++x) {
            const float v = 0.2126f * px(x, y, 0) + 0.7152f * px(x, y, 1) + 0.0722f * px(x, y, 2);
            l[x] = std::clamp(v, 0.0f, kLumClamp);
        }
    }
    double dx = 0, dy = 0;
    if (s.ref.empty()) {
        s.ref = s.lum;
        s.gx.assign(count, 0.0f);
        s.gy.assign(count, 0.0f);
        for (UINT y = 1; y + 1 < s.h; ++y)
            for (UINT x = 1; x + 1 < s.w; ++x) {
                const size_t i = static_cast<size_t>(y) * s.w + x;
                s.gx[i] = 0.5f * (s.ref[i + 1] - s.ref[i - 1]);
                s.gy[i] = 0.5f * (s.ref[i + s.w] - s.ref[i - s.w]);
            }
    } else if (!register_shift(s, dx, dy)) {
        ++s.skipped;
        return;
    }
    s.spread_x0 = std::min(s.spread_x0, dx);
    s.spread_x1 = std::max(s.spread_x1, dx);
    s.spread_y0 = std::min(s.spread_y0, dy);
    s.spread_y1 = std::max(s.spread_y1, dy);
    // Source pixel x shows what the reference shows at x - d; on the fine grid that is
    // ((x + 0.5 - d) * f - 0.5). Each sample is spread over its four nearest fine pixels.
    const float f = static_cast<float>(s.factor);
    const float ox = static_cast<float>(-dx * f) + 0.5f * f - 0.5f;
    const float oy = static_cast<float>(-dy * f) + 0.5f * f - 0.5f;
    for (UINT y = 0; y < s.h; ++y) {
        const float v = y * f + oy;
        if (v < 0.0f || v >= static_cast<float>(s.bh - 1))
            continue;
        const UINT v0 = static_cast<UINT>(v);
        const float fv = v - v0;
        for (UINT x = 0; x < s.w; ++x) {
            const float u = x * f + ox;
            if (u < 0.0f || u >= static_cast<float>(s.bw - 1))
                continue;
            const UINT u0 = static_cast<UINT>(u);
            const float fu = u - u0;
            const float r = px(x, y, 0), g = px(x, y, 1), b = px(x, y, 2);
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
    ++s.joined;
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
    std::vector<float> chan(static_cast<size_t>(s.w) * s.h);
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
                const float v = (s.rgb[i * 3 + c] + fill * fill_weight) / (s.weight[i] + fill_weight);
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
inline float catmull(float t, float a, float b, float c, float d) noexcept
{
    return b + 0.5f * t * (c - a + t * (2 * a - 5 * b + 4 * c - d + t * (3 * (b - c) + d - a)));
}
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

// A long exposure: where the frames agree at a fine pixel (still things: a followed car,
// the ground under a locked camera) the joined picture keeps its detail; where they differ
// (motion) the enlarged average is used, as the joined one shows a different slice of time
// per pixel there. `joined` and `enlarged` are both on the fine grid; the result goes to
// `joined`. Returns the share of pixels taken from the joined picture.
inline double super_blend_motion(const Super& s, std::vector<float>& joined,
                                 const std::vector<float>& enlarged, int n) noexcept
{
    if (s.sq.size() != s.weight.size())
        return 0.0;
    const float inv_n = 1.0f / static_cast<float>(n);
    size_t still = 0;
    for (size_t i = 0; i < s.weight.size(); ++i) {
        float t = 1.0f; // 1 = moving: take the enlarged average
        if (s.weight[i] > 0.5f) {
            const float mean = (0.2126f * s.rgb[i * 3] + 0.7152f * s.rgb[i * 3 + 1] +
                                0.0722f * s.rgb[i * 3 + 2]) / s.weight[i];
            const float var = std::max(0.0f, s.sq[i] / s.weight[i] - mean * mean);
            const float rel = std::sqrt(var) / (mean + 0.02f);
            t = std::clamp((rel - 0.04f) / 0.08f, 0.0f, 1.0f);
        }
        // Flat areas (sky, paint) have no detail to gain, and with few frames per fine
        // pixel the join shows faint dots there: the enlarged average is used for them too.
        {
            const UINT x = static_cast<UINT>(i % s.bw), y = static_cast<UINT>(i / s.bw);
            const auto lum = [&](UINT xx, UINT yy) {
                const size_t k = (static_cast<size_t>(yy) * s.bw + xx) * 3;
                return 0.2126f * enlarged[k] + 0.7152f * enlarged[k + 1] + 0.0722f * enlarged[k + 2];
            };
            const UINT xl = x ? x - 1 : x, xr = x + 1 < s.bw ? x + 1 : x;
            const UINT yu = y ? y - 1 : y, yd = y + 1 < s.bh ? y + 1 : y;
            const float c = lum(x, y);
            const float g = (std::fabs(lum(xr, y) - lum(xl, y)) + std::fabs(lum(x, yd) - lum(x, yu))) /
                            (c + 0.02f * static_cast<float>(n));
            const float detail = std::clamp((g - 0.015f) / 0.03f, 0.0f, 1.0f);
            t = 1.0f - (1.0f - t) * detail;
        }
        if (t < 0.5f)
            ++still;
        for (int c = 0; c < 3; ++c) {
            const size_t k = i * 3 + c;
            joined[k] = joined[k] + (enlarged[k] - joined[k]) * t;
        }
    }
    (void)inv_n;
    return static_cast<double>(still) / static_cast<double>(s.weight.size());
}

// Each source pixel covers `factor` x `factor` fine pixels, so even a perfect join is that
// box blurred. An unsharp mask with a radius of about that box takes most of it back:
// out = in + amount * (in - blur(in)), per channel, with the luminance step limited so
// bright edges do not ring. `sum` holds `n` summed frames on the fine grid.
inline void super_sharpen(const Super& s, std::vector<float>& sum, float amount) noexcept
{
    if (amount <= 0.0f || s.factor <= 1)
        return;
    const UINT w = s.bw, h = s.bh;
    const float sigma = 0.5f * static_cast<float>(s.factor);
    const int r = static_cast<int>(std::ceil(sigma * 2.5f));
    std::vector<float> k(static_cast<size_t>(2 * r + 1));
    float ks = 0;
    for (int i = -r; i <= r; ++i)
        ks += k[static_cast<size_t>(i + r)] = std::exp(-0.5f * i * i / (sigma * sigma));
    for (float& v : k)
        v /= ks;
    std::vector<float> tmp(sum.size()), blur(sum.size());
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x)
            for (int c = 0; c < 3; ++c) {
                float a = 0;
                for (int i = -r; i <= r; ++i) {
                    const int xx = std::clamp(static_cast<int>(x) + i, 0, static_cast<int>(w) - 1);
                    a += k[static_cast<size_t>(i + r)] * sum[(static_cast<size_t>(y) * w + xx) * 3 + c];
                }
                tmp[(static_cast<size_t>(y) * w + x) * 3 + c] = a;
            }
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x)
            for (int c = 0; c < 3; ++c) {
                float a = 0;
                for (int i = -r; i <= r; ++i) {
                    const int yy = std::clamp(static_cast<int>(y) + i, 0, static_cast<int>(h) - 1);
                    a += k[static_cast<size_t>(i + r)] * tmp[(static_cast<size_t>(yy) * w + x) * 3 + c];
                }
                blur[(static_cast<size_t>(y) * w + x) * 3 + c] = a;
            }
    for (size_t i = 0; i < sum.size(); ++i) {
        const float v = sum[i];
        const float out = v + amount * (v - blur[i]);
        // No new overshoot past twice the local value or below zero.
        sum[i] = std::clamp(out, 0.0f, std::max(v, blur[i]) * 2.0f);
    }
}

} // namespace capture
