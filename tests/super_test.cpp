// Offline check of the super resolution join: a detailed scene is rendered at a fine
// resolution, box-filtered down to many low-resolution frames with known sub-pixel shifts,
// joined at 2x, and compared with the truth at 2x against a plain bilinear upscale.
#include "capture/super.hpp"

#include <cstdio>
#include <cstdlib>
#include <random>

using namespace capture;

static float scene(double x, double y) // x, y in low-res pixels
{
    const double r = std::sqrt((x - 40) * (x - 40) + (y - 30) * (y - 30));
    double v = 0.5 + 0.4 * std::sin(r * r * 0.02);                 // zone plate
    v += (std::fmod(std::floor(x * 1.7) + std::floor(y * 1.3), 2.0) ? 0.2 : -0.2) * (x > 60);
    return static_cast<float>(std::clamp(v, 0.0, 1.5));
}

// One low-res frame: pixel (x, y) shows the scene at (x + 0.5 + dx ...) box-filtered.
static std::vector<float> frame(UINT w, UINT h, double dx, double dy)
{
    std::vector<float> out(static_cast<size_t>(w) * h);
    const int ss = 6;
    for (UINT y = 0; y < h; ++y)
        for (UINT x = 0; x < w; ++x) {
            double acc = 0;
            for (int j = 0; j < ss; ++j)
                for (int i = 0; i < ss; ++i)
                    acc += scene(x + (i + 0.5) / ss - dx, y + (j + 0.5) / ss - dy);
            out[static_cast<size_t>(y) * w + x] = static_cast<float>(acc / (ss * ss));
        }
    return out;
}

static Super sized(UINT w, UINT h, UINT f, bool match)
{
    Super s;
    s.factor = f;
    s.w = w;
    s.h = h;
    s.bw = w * f;
    s.bh = h * f;
    s.match = match;
    s.rgb.assign(static_cast<size_t>(s.bw) * s.bh * 3, 0.0f);
    s.weight.assign(static_cast<size_t>(s.bw) * s.bh, 0.0f);
    return s;
}

static double halton(int i, int b)
{
    double q = 1, r = 0;
    for (; i > 0; i /= b) {
        q /= b;
        r += q * (i % b);
    }
    return r;
}

// Error against the scene itself on the fine grid (each fine pixel's own box).
static double error_to_scene(const std::vector<float>& pic, UINT bw, UINT bh, UINT f)
{
    double e = 0;
    size_t cnt = 0;
    for (UINT y = 4 * f; y < bh - 4 * f; ++y)
        for (UINT x = 4 * f; x < bw - 4 * f; ++x, ++cnt) {
            double t = 0;
            for (int j = 0; j < 5; ++j)
                for (int i = 0; i < 5; ++i)
                    t += scene((x + (i + 0.5) / 5) / f, (y + (j + 0.5) / 5) / f) / 25;
            const double d = pic[(static_cast<size_t>(y) * bw + x) * 3] - t;
            e += d * d;
        }
    return std::sqrt(e / cnt);
}

// Strength of a pattern repeating every source pixel, in the smooth lit area (x < 40).
static double grid(const std::vector<float>& joined, const std::vector<float>& plain, UINT bw, UINT bh, UINT f)
{
    // Against the enlarged plain average, which has no grid: the scene's own slopes drop out.
    std::vector<float> avg(plain.size() / 3), pic(joined.size());
    for (size_t i = 0; i < avg.size(); ++i)
        avg[i] = plain[i * 3];
    for (UINT y = 0; y < bh; ++y)
        for (UINT x = 0; x < bw; ++x) {
            const size_t i = (static_cast<size_t>(y) * bw + x) * 3;
            pic[i] = joined[i] / sample_bilinear(avg, bw / f, bh / f, (x + 0.5f) / f - 0.5f, (y + 0.5f) / f - 0.5f);
        }
    std::vector<double> ph(static_cast<size_t>(f) * f, 0.0);
    double worst = 0;
    const UINT cell = 8 * f; // local: a grid that changes over the picture still counts
    for (UINT cy = cell; cy + 2 * cell < bh; cy += cell)
        for (UINT cx = cell; cx + cell < 40 * f; cx += cell) {
            std::fill(ph.begin(), ph.end(), 0.0);
            double all = 0;
            for (UINT y = 0; y < cell; ++y)
                for (UINT x = 0; x < cell; ++x) {
                    const double v = pic[(static_cast<size_t>(cy + y) * bw + cx + x) * 3];
                    ph[static_cast<size_t>(y % f) * f + x % f] += v;
                    all += v;
                }
            double var = 0;
            for (const double v : ph)
                var += (v * f * f / all - 1) * (v * f * f / all - 1);
            worst = std::max(worst, std::sqrt(var / ph.size()));
        }
    return worst;
}

static int more_checks()
{
    int bad = 0;
    const auto check = [&](bool ok, const char* what) {
        std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
        bad += !ok;
    };
    const UINT w = 120, h = 90, f = 3;
    const int n = 72;
    // Smooth picture under a light that pulses and moves: any grid is the join's doing.
    const auto lit = [&](bool pulse, bool match, double& worst_shift) {
        Super s = sized(w, h, f, match);
        s.anchor = match;
        std::vector<float> sum(static_cast<size_t>(w) * h * 3, 0.0f);
        worst_shift = 0;
        for (int k = 0; k < n; ++k) {
            const double dx = (halton(k + 1, 2) - 0.5) * 2, dy = (halton(k + 1, 3) - 0.5) * 2;
            std::vector<float> img(static_cast<size_t>(w) * h * 3);
            for (UINT y = 0; y < h; ++y)
                for (UINT x = 0; x < w; ++x) {
                    const double u = x - dx, v = y - dy;
                    const double base = 0.4 + 0.1 * std::sin(u * 0.21) + 0.1 * std::sin(v * 0.17) +
                                        (u > 60 ? 0.15 * std::sin(u * 1.1) * std::sin(v * 0.9) : 0.0);
                    for (int c = 0; c < 3; ++c) {
                        const double lamp = pulse ? 1 + 0.6 * std::exp(-u / 50) * std::sin(k * 0.35 + c * 2) : 1;
                        img[(static_cast<size_t>(y) * w + x) * 3 + c] = static_cast<float>(base * lamp);
                    }
                }
            static double fx = 0, fy = 0;
            if (!k) {
                fx = dx;
                fy = dy;
            }
            const auto at = [&](UINT x, UINT y, int c) { return img[(static_cast<size_t>(y) * w + x) * 3 + c]; };
            const double before_x1 = s.spread_x1, before_x0 = s.spread_x0;
            super_add(s, at);
            if (k && s.spread_x1 > before_x1)
                worst_shift = std::max(worst_shift, std::fabs(s.spread_x1 - (dx - fx)));
            if (k && s.spread_x0 < before_x0)
                worst_shift = std::max(worst_shift, std::fabs(s.spread_x0 - (dx - fx)));
            for (size_t i = 0; i < sum.size(); ++i)
                sum[i] += img[i];
        }
        std::vector<float> plain = sum;
        super_finish(s, sum, n);
        double a = 0, b = 0;
        for (const float v : sum)
            a += v;
        for (const float v : plain)
            b += v;
        std::printf("  pulse %d match %d: joined %d, shift error %.4f, grid %.5f, brightness %.4f\n", pulse,
                    match, s.joined, worst_shift, grid(sum, plain, s.bw, s.bh, f), a / (f * f) / b);
        worst_shift = std::max(worst_shift, std::fabs(a / (f * f) / b - 1) * 10);
        return s.joined == n ? grid(sum, plain, s.bw, s.bh, f) : 1.0;
    };
    double e0 = 0, e1 = 0, e2 = 0, e3 = 0;
    const double steady_off = lit(false, false, e0), steady_on = lit(false, true, e1);
    const double pulse_off = lit(true, false, e2), pulse_on = lit(true, true, e3);
    check(steady_on < steady_off + 0.002, "matching leaves a steady scene alone");
    check(pulse_on < pulse_off / 5, "matching removes most of the grid a pulsing light leaves");
    check(e1 < 0.05 && e3 < 0.1, "shift and brightness stay right with matching");

    // Detail, and the size of the correction.
    for (const UINT ff : {2u, 3u, 4u}) {
        Super s = sized(w, h, ff, true);
        s.anchor = true;
        std::vector<float> sum(static_cast<size_t>(w) * h * 3, 0.0f);
        const int m = static_cast<int>(std::min(96u, 8 * ff * ff));
        for (int k = 0; k < m; ++k) {
            const auto img = k ? frame(w, h, (halton(k, 2) - 0.5) * 2, (halton(k, 3) - 0.5) * 2) : frame(w, h, 0, 0);
            super_add(s, [&](UINT x, UINT y, int) { return img[static_cast<size_t>(y) * w + x]; });
            for (size_t i = 0; i < sum.size(); ++i)
                sum[i] += img[i / 3];
        }
        super_finish(s, sum, m);
        for (float& v : sum)
            v /= static_cast<float>(m);
        const double plain = error_to_scene(sum, s.bw, s.bh, ff);
        std::vector<float> a = sum, b = sum;
        super_sharpen(s, a, 0.6f);
        super_sharpen(s, b, 1.0f);
        const double e60 = error_to_scene(a, s.bw, s.bh, ff), e100 = error_to_scene(b, s.bw, s.bh, ff);
        std::printf("  %ux: join %.4f, sharpening 60%% %.4f, 100%% %.4f\n", ff, plain, e60, e100);
        check(e60 < plain && e100 < plain, "sharpening brings the picture closer to the scene");
    }

    // Strong edges: few frames against the same picture joined from very many. What differs is
    // the dots an uneven spread of samples leaves.
    for (const UINT ff : {2u, 3u}) {
        const auto edges = [](double x, double y) {
            const double a = x + 0.13 * y, b = y - 0.09 * x;
            return static_cast<float>((std::fmod(a + 200, 23.0) < 11 ? 0.9 : 0.05) * (std::fmod(b + 200, 31.0) < 17 ? 1.0 : 0.3));
        };
        const auto join = [&](int m, bool anchor) {
            Super s = sized(w, h, ff, true);
            s.anchor = anchor;
            std::vector<float> sum(static_cast<size_t>(w) * h * 3, 0.0f), img(static_cast<size_t>(w) * h);
            for (int k = 0; k < m; ++k) {
                const double dx = (halton(k + 1, 2) - 0.5) * 2, dy = (halton(k + 1, 3) - 0.5) * 2;
                for (UINT y = 0; y < h; ++y)
                    for (UINT x = 0; x < w; ++x) {
                        float v = 0;
                        for (int j = 0; j < 4; ++j)
                            for (int i = 0; i < 4; ++i)
                                v += edges(x + (i + 0.5) / 4 - dx, y + (j + 0.5) / 4 - dy) / 16;
                        img[static_cast<size_t>(y) * w + x] = v;
                    }
                super_add(s, [&](UINT x, UINT y, int) { return img[static_cast<size_t>(y) * w + x]; });
                for (size_t i = 0; i < sum.size(); ++i)
                    sum[i] += img[i / 3];
            }
            super_finish(s, sum, m);
            for (float& v : sum)
                v /= static_cast<float>(m);
            return sum;
        };
        const auto sharpened = [&](std::vector<float> pic, bool anchor, float amount) {
            Super s = sized(w, h, ff, true);
            s.anchor = anchor;
            super_sharpen(s, pic, amount);
            return pic;
        };
        const auto apart = [&](const std::vector<float>& a, const std::vector<float>& b) {
            double e = 0;
            size_t cnt = 0;
            for (UINT y = 4 * ff; y < (h - 4) * ff; ++y)
                for (UINT x = 4 * ff; x < (w - 4) * ff; ++x, ++cnt) {
                    const size_t i = (static_cast<size_t>(y) * w * ff + x) * 3;
                    e += (a[i] - b[i]) * (a[i] - b[i]);
                }
            return std::sqrt(e / cnt);
        };
        const int m = static_cast<int>(8 * ff * ff);
        const auto dense = join(900, true), old_way = join(m, false), new_way = join(m, true);
        double was = 0, now = 0;
        for (const float amount : {0.0f, 0.6f, 1.0f}) {
            const auto many = sharpened(dense, true, amount);
            was = apart(sharpened(old_way, true, amount), many);
            now = apart(sharpened(new_way, true, amount), many);
            std::printf("  %ux edges, sharpening %.0f%%: dots %.4f before, %.4f now\n", ff, amount * 100, was, now);
        }
        check(now < was * 0.6, "fewer dots on strong edges");
    }

    // A long exposure of a followed car: the left half stands still in the picture, the right
    // half streams past. The still half must line up and keep its detail, the other must blur
    // without dots.
    for (const int m : {16, 60}) {
        const UINT ff = 3;
        const auto weave = [](double x, double y) {
            const double u = x * 0.9 + y * 0.25, v = y * 0.9 - x * 0.25;
            return 0.35 + 0.12 * std::sin(u * 2.4) * std::sin(v * 2.1) + (std::fmod(u + 300, 27.0) < 3 ? 0.35 : 0.0);
        };
        const auto town = [](double x, double y) {
            return 0.5 + 0.2 * std::sin(x * 0.35) + 0.15 * std::sin(y * 0.4 + x * 0.1) +
                   (std::fmod(x + 3000, 19.0) < 6 ? 0.25 : 0.0);
        };
        const auto run = [&](bool now, double reach, double& still_err, double& dots, double& share, int& used,
                             double& shift_err) {
            Super s = sized(w, h, ff, false);
            s.sq.assign(s.weight.size(), 0.0f);
            s.anchor = s.agree = now;
            std::vector<float> sum(static_cast<size_t>(w) * h * 3, 0.0f), img(static_cast<size_t>(w) * h);
            double fx = 0, fy = 0;
            shift_err = 0;
            for (int k = 0; k < m; ++k) {
                // What was asked for shows two frames later, the other way round.
                s.asked.emplace_back(-(halton(k + 1, 2) - 0.5) * reach, -(halton(k + 1, 3) - 0.5) * reach);
                const double dx = k < 2 ? 0.0 : (halton(k - 1, 2) - 0.5) * reach;
                const double dy = k < 2 ? 0.0 : (halton(k - 1, 3) - 0.5) * reach;
                if (!k) {
                    fx = dx;
                    fy = dy;
                }
                const double run_x = k * 18.0 / m;
                for (UINT y = 0; y < h; ++y)
                    for (UINT x = 0; x < w; ++x) {
                        double v = 0;
                        for (int j = 0; j < 4; ++j)
                            for (int i = 0; i < 4; ++i) {
                                const double u = x + (i + 0.5) / 4 - dx, q = y + (j + 0.5) / 4 - dy;
                                v += (u < 60 ? weave(u, q) : town(u + run_x, q)) / 16;
                            }
                        img[static_cast<size_t>(y) * w + x] = static_cast<float>(v);
                    }
                super_add(s, [&](UINT x, UINT y, int) { return img[static_cast<size_t>(y) * w + x]; });
                if (s.joined > k - s.skipped) // this frame went in
                    shift_err = std::max(shift_err, std::hypot(s.at_x - (dx - fx), s.at_y - (dy - fy)));
                for (size_t i = 0; i < sum.size(); ++i)
                    sum[i] += img[i / 3];
            }
            used = s.joined;
            std::vector<float> enlarged = sum;
            super_enlarge(s, enlarged);
            super_finish(s, sum, m);
            super_sharpen(s, sum, 0.6f);
            share = super_blend_motion(s, sum, enlarged);
            double e = 0, d = 0;
            size_t ce = 0, cd = 0;
            for (UINT y = 5 * ff; y < (h - 5) * ff; ++y)
                for (UINT x = 5 * ff; x < (w - 5) * ff; ++x) {
                    const size_t i = (static_cast<size_t>(y) * s.bw + x) * 3;
                    const double v = sum[i] / m;
                    if (x < 55 * ff) {
                        double t = 0;
                        for (int j = 0; j < 3; ++j)
                            for (int q = 0; q < 3; ++q)
                                t += weave((x + (q + 0.5) / 3) / ff - fx, (y + (j + 0.5) / 3) / ff - fy) / 9;
                        e += (v - t) * (v - t);
                        ++ce;
                    } else if (x > 66 * ff) { // against its own neighbours: dots stand out
                        const double a = (sum[i - 3] + sum[i + 3] + sum[i - s.bw * 3] + sum[i + s.bw * 3]) / 4 / m;
                        d += (v - a) * (v - a);
                        ++cd;
                    }
                }
            still_err = std::sqrt(e / ce);
            dots = std::sqrt(d / cd);
        };
        double e0, d0, s0, e1, d1, s1, r0, r1;
        int j0, j1;
        run(false, 2.0, e0, d0, s0, j0, r0);
        run(true, 1.0, e1, d1, s1, j1, r1);
        std::printf("  exposure of %d frames: joined %d then %d now, shift off by up to %.2f then %.3f now, still part off by %.4f then %.4f now, "
                    "dots %.5f then %.5f now, share %.2f\n", m, j0, j1, r0, r1, e0, e1, d0, d1, s1);
        check(j1 == m && r1 < 0.1 && e1 < 0.045 && d1 < 0.004, "a followed car keeps its detail, what streams past has no dots");
    }

    // Flat areas keep their level and their noise is not raised.
    {
        Super s = sized(w, h, 2, false);
        std::mt19937 rng(3);
        std::normal_distribution<float> d(0.5f, 0.0008f);
        std::vector<float> flat(static_cast<size_t>(s.bw) * s.bh * 3);
        for (float& v : flat)
            v = d(rng);
        const std::vector<float> was = flat;
        super_sharpen(s, flat, 1.0f);
        double a = 0, b = 0;
        for (size_t i = 0; i < flat.size(); ++i) {
            a += (flat[i] - 0.5) * (flat[i] - 0.5);
            b += (was[i] - 0.5) * (was[i] - 0.5);
        }
        check(a < b * 1.1, "sharpening leaves flat areas alone");
    }

    // Screen size: narrower pattern plus restore against the old wide pattern.
    {
        const auto still = [&](double reach, bool restore) {
            std::vector<float> sum(static_cast<size_t>(w) * h * 3, 0.0f);
            for (int k = 0; k < 24; ++k) {
                const auto img = frame(w, h, (halton(k + 1, 2) - 0.5) * reach, (halton(k + 1, 3) - 0.5) * reach);
                for (size_t i = 0; i < sum.size(); ++i)
                    sum[i] += img[i / 3] / 24;
            }
            if (restore)
                still_restore(sum, w, h);
            return error_to_scene(sum, w, h, 1);
        };
        const double was = still(2.0, false), narrow = still(1.0, false), now = still(1.0, true);
        std::printf("  screen size: was %.4f, narrower %.4f, restored %.4f\n", was, narrow, now);
        check(narrow < was && now < narrow, "screen-size stills are sharper than before");
    }
    return bad;
}

int main()
{
    const UINT w = 120, h = 90, f = 2;
    Super s;
    s.factor = f;
    s.w = w;
    s.h = h;
    s.bw = w * f;
    s.bh = h * f;
    s.rgb.assign(static_cast<size_t>(s.bw) * s.bh * 3, 0.0f);
    s.weight.assign(static_cast<size_t>(s.bw) * s.bh, 0.0f);
    std::vector<float> sum(static_cast<size_t>(w) * h * 3, 0.0f);
    std::mt19937 rng(7);
    std::uniform_real_distribution<double> u(-1.0, 1.0);
    const int n = 48;
    double worst_reg = 0;
    std::vector<float> first;
    for (int k = 0; k < n; ++k) {
        // Content shifted by +d: frame(x) = scene(x - d), so frame(x + d) = ref-ish(x).
        const double dx = k ? u(rng) : 0.0, dy = k ? u(rng) : 0.0;
        const auto img = frame(w, h, dx, dy);
        if (!k)
            first = img;
        const int before = s.joined;
        super_add(s, [&](UINT x, UINT y, int) { return img[static_cast<size_t>(y) * w + x]; });
        if (s.joined == before)
            std::printf("frame %d skipped\n", k);
        if (k) {
            double ex = 0, ey = 0;
            // re-run registration to read the estimate
            Super t = s;
            t.lum.assign(img.begin(), img.end());
            register_shift(t, ex, ey);
            worst_reg = std::max(worst_reg, std::max(std::fabs(ex - dx), std::fabs(ey - dy)));
        }
        for (size_t i = 0; i < img.size(); ++i)
            for (int c = 0; c < 3; ++c)
                sum[i * 3 + c] += img[i];
    }
    super_finish(s, sum, n);
    const char* amt = std::getenv("SR_SHARPEN");
    super_sharpen(s, sum, amt ? static_cast<float>(std::atof(amt)) : 0.0f);
    // Truth at 2x and the baseline (bilinear upscale of one frame).
    double err_join = 0, err_base = 0;
    size_t cnt = 0;
    for (UINT y = 8; y < s.bh - 8; ++y)
        for (UINT x = 8; x < s.bw - 8; ++x) {
            double t = 0;
            const int ss = 6;
            for (int j = 0; j < ss; ++j)
                for (int i = 0; i < ss; ++i)
                    t += scene((x + (i + 0.5) / ss) / f, (y + (j + 0.5) / ss) / f);
            t /= ss * ss;
            const double joined = sum[(static_cast<size_t>(y) * s.bw + x) * 3] / n;
            const double base = sample_bilinear(first, w, h, (x + 0.5f) / f - 0.5f, (y + 0.5f) / f - 0.5f);
            err_join += (joined - t) * (joined - t);
            err_base += (base - t) * (base - t);
            ++cnt;
        }
    std::printf("joined %d skipped %d, worst registration error %.4f px\n", s.joined, s.skipped, worst_reg);
    std::printf("rms vs truth: joined %.4f, bilinear upscale %.4f\n", std::sqrt(err_join / cnt),
                std::sqrt(err_base / cnt));
    if (!(std::sqrt(err_join / cnt) < std::sqrt(err_base / cnt)))
        return 1;
    return more_checks();
}
