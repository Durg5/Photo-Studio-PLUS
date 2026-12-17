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
    return std::sqrt(err_join / cnt) < std::sqrt(err_base / cnt) ? 0 : 1;
}
