#include "capture/dng.hpp"

#include "capture/tone.hpp"
#include "core/log.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace capture {
namespace {

constexpr uint32_t kBlack = 512;
constexpr uint32_t kWhite = 16383;
// Paper white lands here in the green plane, or lower when the picture needs more headroom.
constexpr float kTargetWhite = 0.75f;
// Virtual sensor: full well sets the shot noise, read noise the floor.
constexpr float kFullWellE = 48000.0f;
constexpr float kReadNoiseE = 3.2f;
constexpr uint32_t kRowsPerStrip = 64;

using M3 = float[3][3];

// Linear Rec.709 (D65) -> XYZ (D65).
constexpr float kRgbToXyz[3][3] = {{0.4124564f, 0.3575761f, 0.1804375f},
                                   {0.2126729f, 0.7151522f, 0.0721750f},
                                   {0.0193339f, 0.1191920f, 0.9503041f}};

bool invert(const float m[3][3], float o[3][3]) noexcept
{
    const float det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) -
                      m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                      m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
    if (std::fabs(det) < 1e-9f)
        return false;
    const float i = 1.0f / det;
    o[0][0] = (m[1][1] * m[2][2] - m[1][2] * m[2][1]) * i;
    o[0][1] = (m[0][2] * m[2][1] - m[0][1] * m[2][2]) * i;
    o[0][2] = (m[0][1] * m[1][2] - m[0][2] * m[1][1]) * i;
    o[1][0] = (m[1][2] * m[2][0] - m[1][0] * m[2][2]) * i;
    o[1][1] = (m[0][0] * m[2][2] - m[0][2] * m[2][0]) * i;
    o[1][2] = (m[0][2] * m[1][0] - m[0][0] * m[1][2]) * i;
    o[2][0] = (m[1][0] * m[2][1] - m[1][1] * m[2][0]) * i;
    o[2][1] = (m[0][1] * m[2][0] - m[0][0] * m[2][1]) * i;
    o[2][2] = (m[0][0] * m[1][1] - m[0][1] * m[1][0]) * i;
    return true;
}

// --- deterministic noise -------------------------------------------------------------

inline uint64_t splitmix64(uint64_t x) noexcept
{
    x += 0x9E3779B97F4A7C15ull;
    uint64_t z = x;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

inline float gaussian(uint64_t seed, uint32_t x, uint32_t y, uint64_t salt) noexcept
{
    const uint64_t h = seed ^ (static_cast<uint64_t>(y) << 32) ^ x ^ salt;
    double u1 = static_cast<double>(splitmix64(h) >> 11) / 9007199254740992.0;
    const double u2 =
        static_cast<double>(splitmix64(h ^ 0xA5A5A5A55A5A5A5Aull) >> 11) / 9007199254740992.0;
    u1 = std::max(u1, 1e-12);
    return static_cast<float>(std::sqrt(-2.0 * std::log(u1)) * std::cos(6.283185307179586 * u2));
}

// --- TIFF writer ---------------------------------------------------------------------

struct Entry {
    uint16_t tag;
    uint16_t type; // 1 BYTE, 2 ASCII, 3 SHORT, 4 LONG, 5 RATIONAL, 7 UNDEFINED, 10 SRATIONAL, 12 DOUBLE
    uint32_t count;
    std::vector<uint8_t> bytes;
};

template <class T> void put(std::vector<uint8_t>& o, T v)
{
    uint8_t b[sizeof(T)];
    std::memcpy(b, &v, sizeof b);
    o.insert(o.end(), b, b + sizeof b);
}

Entry shorts(uint16_t tag, std::initializer_list<uint16_t> v)
{
    Entry e{tag, 3, static_cast<uint32_t>(v.size()), {}};
    for (uint16_t x : v)
        put(e.bytes, x);
    return e;
}
Entry longs(uint16_t tag, const std::vector<uint32_t>& v)
{
    Entry e{tag, 4, static_cast<uint32_t>(v.size()), {}};
    for (uint32_t x : v)
        put(e.bytes, x);
    return e;
}
Entry bytes(uint16_t tag, uint16_t type, std::initializer_list<uint8_t> v)
{
    return Entry{tag, type, static_cast<uint32_t>(v.size()), std::vector<uint8_t>(v)};
}
Entry ascii(uint16_t tag, const char* s)
{
    Entry e{tag, 2, static_cast<uint32_t>(std::strlen(s) + 1), {}};
    e.bytes.assign(s, s + e.count);
    return e;
}
Entry rationals(uint16_t tag, std::initializer_list<double> v, uint32_t den)
{
    Entry e{tag, 5, static_cast<uint32_t>(v.size()), {}};
    for (double x : v) {
        put(e.bytes, static_cast<uint32_t>(std::clamp(std::round(x * den), 0.0, 4294967295.0)));
        put(e.bytes, den);
    }
    return e;
}
Entry srationals(uint16_t tag, const std::vector<double>& v, int32_t den)
{
    Entry e{tag, 10, static_cast<uint32_t>(v.size()), {}};
    for (double x : v) {
        put(e.bytes, static_cast<int32_t>(std::clamp(std::round(x * den), -2147483648.0, 2147483647.0)));
        put(e.bytes, den);
    }
    return e;
}
Entry doubles(uint16_t tag, const std::vector<double>& v)
{
    Entry e{tag, 12, static_cast<uint32_t>(v.size()), {}};
    for (double x : v)
        put(e.bytes, x);
    return e;
}

size_t ifd_span(const std::vector<Entry>& es)
{
    size_t span = 2 + 12 * es.size() + 4;
    for (const Entry& e : es)
        if (e.bytes.size() > 4)
            span += e.bytes.size() + (e.bytes.size() & 1);
    return span;
}

void emit_ifd(std::vector<Entry> es, size_t base, std::vector<uint8_t>& out)
{
    std::sort(es.begin(), es.end(), [](const Entry& a, const Entry& b) { return a.tag < b.tag; });
    size_t data = base + 2 + 12 * es.size() + 4;
    std::vector<uint8_t> extra;
    put(out, static_cast<uint16_t>(es.size()));
    for (const Entry& e : es) {
        put(out, e.tag);
        put(out, e.type);
        put(out, e.count);
        if (e.bytes.size() <= 4) {
            uint8_t inl[4] = {};
            std::memcpy(inl, e.bytes.data(), e.bytes.size());
            out.insert(out.end(), inl, inl + 4);
        } else {
            put(out, static_cast<uint32_t>(data));
            extra.insert(extra.end(), e.bytes.begin(), e.bytes.end());
            if (e.bytes.size() & 1)
                extra.push_back(0);
            data += e.bytes.size() + (e.bytes.size() & 1);
        }
    }
    put(out, uint32_t{0});
    out.insert(out.end(), extra.begin(), extra.end());
}

} // namespace

bool dng_write(const std::wstring& path, const DngShot& in, const DngRows& rows) noexcept
{
    try {
        const uint32_t w = in.width & ~1u, h = in.height & ~1u;
        if (w < 2 || h < 2)
            return false;

        // Neutral virtual sensor: its native planes are Rec.709, so XYZ -> camera is the
        // inverse of RGB -> XYZ and AsShotNeutral is 1/1/1. The picture is already white
        // balanced the way photo mode showed it; the converter's Temp/Tint start there.
        float color_matrix[3][3];
        if (!invert(kRgbToXyz, color_matrix))
            return false;
        const float iso = std::max(static_cast<float>(in.iso), 50.0f) / 100.0f;
        const float target = raw_white(kTargetWhite, in.peak * std::max(iso, 0.5f));
        const float gain = target * std::max(iso, 0.5f);
        // The noise follows the scale, so extra headroom does not make the picture grainier.
        const float k = target / kTargetWhite;
        const float a = iso / kFullWellE * k;
        const float b = (kReadNoiseE / kFullWellE) * (kReadNoiseE / kFullWellE) * iso * iso * k * k;
        const float span = static_cast<float>(kWhite - kBlack);
        const uint64_t seed = 0x5053505241570001ull ^ w ^ (static_cast<uint64_t>(h) << 32);

        std::vector<uint16_t> mosaic(static_cast<size_t>(w) * h);
        std::vector<float> line(static_cast<size_t>(in.width) * 3);
        for (uint32_t y = 0; y < h; ++y) {
            rows(y, line.data());
            uint16_t* o = mosaic.data() + static_cast<size_t>(y) * w;
            for (uint32_t x = 0; x < w; ++x) {
                // RGGB: R at (0,0), G at (1,0) and (0,1), B at (1,1).
                const int plane = ((x & 1) == 0 && (y & 1) == 0) ? 0 : ((x & 1) && (y & 1)) ? 2 : 1;
                const float lin = line[static_cast<size_t>(x) * 3 + plane] * gain;
                const float s = std::clamp(lin, 0.0f, 1.0f);
                const float sigma = std::sqrt(std::max(a * s + b, 0.0f));
                const float noisy = lin + gaussian(seed, x, y, static_cast<uint64_t>(plane)) * sigma;
                const float dn = static_cast<float>(kBlack) + std::clamp(noisy, 0.0f, 1.0f) * span;
                o[x] = static_cast<uint16_t>(std::clamp(std::round(dn), 0.0f, static_cast<float>(kWhite)));
            }
        }

        const uint32_t rps = std::max(std::min(kRowsPerStrip, h), 2u) & ~1u;
        const uint32_t n_strips = (h + rps - 1) / rps;
        std::vector<uint32_t> counts(n_strips);
        for (uint32_t s = 0; s < n_strips; ++s)
            counts[s] = (std::min((s + 1) * rps, h) - s * rps) * w * 2;

        SYSTEMTIME t;
        GetLocalTime(&t);
        char datetime[24];
        std::snprintf(datetime, sizeof datetime, "%04u:%02u:%02u %02u:%02u:%02u", t.wYear,
                      t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        const double exposure = in.exposure_seconds > 0 ? in.exposure_seconds : 1.0 / 125.0;

        std::vector<Entry> exif = {
            rationals(33434, {std::max(exposure, 1e-5)}, 1000000), // ExposureTime
            rationals(33437, {1.8}, 100),                           // FNumber
            shorts(34855, {static_cast<uint16_t>(std::clamp(in.iso, 25u, 65535u))}),
            bytes(36864, 7, {'0', '2', '3', '2'}), // ExifVersion
            ascii(36867, datetime),                // DateTimeOriginal
            rationals(37386, {35.0}, 1000),        // FocalLength
        };

        std::vector<double> cm;
        for (auto& r : color_matrix)
            for (float c : r)
                cm.push_back(c);
        const double baseline = -std::log2(target);

        std::vector<Entry> ifd0 = {
            longs(254, {0}),
            longs(256, {w}),
            longs(257, {h}),
            shorts(258, {16}),
            shorts(259, {1}),
            shorts(262, {32803}), // CFA
            ascii(271, "Photo Studio PLUS"),
            ascii(272, "Virtual Camera"),
            longs(273, std::vector<uint32_t>(n_strips, 0)),
            shorts(274, {1}),
            shorts(277, {1}),
            longs(278, {rps}),
            longs(279, counts),
            shorts(284, {1}),
            ascii(305, "Photo Studio PLUS"),
            ascii(306, datetime),
            shorts(339, {1}),
            shorts(33421, {2, 2}),
            bytes(33422, 1, {0, 1, 1, 2}), // RGGB
            longs(34665, {0}),             // Exif IFD
            bytes(50706, 1, {1, 4, 0, 0}),
            bytes(50707, 1, {1, 3, 0, 0}),
            ascii(50708, "PhotoStudioPLUS Virtual Camera"),
            bytes(50710, 1, {0, 1, 2}),
            shorts(50711, {1}),
            shorts(50713, {1, 1}),
            shorts(50714, {static_cast<uint16_t>(kBlack)}),
            longs(50717, {kWhite}),
            rationals(50718, {1.0, 1.0}, 1), // DefaultScale (H, V)
            shorts(50719, {0, 0}),
            shorts(50720, {static_cast<uint16_t>(std::min(w, 65535u)),
                           static_cast<uint16_t>(std::min(h, 65535u))}),
            srationals(50721, cm, 10000),            // ColorMatrix1
            rationals(50728, {1.0, 1.0, 1.0}, 100000), // AsShotNeutral
            srationals(50730, {baseline}, 100000),   // BaselineExposure
            rationals(50731, {1.0}, 1),
            rationals(50732, {0.5}, 2),
            rationals(50733, {1.0}, 1),
            shorts(50778, {21}), // D65
            longs(50829, {0, 0, h, w}),
            doubles(51041, {a, b, a, b, a, b}), // NoiseProfile
        };

        const size_t base0 = 8;
        const size_t base_exif = base0 + ifd_span(ifd0);
        size_t base_raw = base_exif + ifd_span(exif);
        base_raw += base_raw & 1;
        std::vector<uint32_t> offsets(n_strips);
        size_t cursor = base_raw;
        for (uint32_t s = 0; s < n_strips; ++s) {
            offsets[s] = static_cast<uint32_t>(cursor);
            cursor += counts[s];
        }
        if (cursor > 0xFFFFFFFFull)
            return false;
        for (Entry& e : ifd0) {
            if (e.tag == 273)
                e = longs(273, offsets);
            else if (e.tag == 34665)
                e = longs(34665, {static_cast<uint32_t>(base_exif)});
        }

        std::vector<uint8_t> head;
        head.insert(head.end(), {'I', 'I', 42, 0});
        put(head, static_cast<uint32_t>(base0));
        emit_ifd(ifd0, base0, head);
        emit_ifd(exif, base_exif, head);
        head.resize(base_raw, 0);

        FILE* f = nullptr;
        if (_wfopen_s(&f, path.c_str(), L"wb") != 0 || !f)
            return false;
        bool ok = std::fwrite(head.data(), 1, head.size(), f) == head.size();
        ok = ok && std::fwrite(mosaic.data(), 2, mosaic.size(), f) == mosaic.size();
        ok = std::fclose(f) == 0 && ok;
        if (!ok)
            return false;
        PSP_INFO("dng: %ux%u RGGB, %u strips, ISO %u, %.4f s, white at %.3f, peak %.2f%s", w, h,
                 n_strips, in.iso, exposure, target, in.peak,
                 in.hdr_source ? "" : " (SDR source: highlights above white were already tone mapped)");
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace capture
