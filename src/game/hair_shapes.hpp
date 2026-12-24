#pragma once
// The solid shapes hair rests on (head, shoulders, seat, headrest), as listed for one hair step.
// Each has its place now and at the start of the step, both seen from the character now, and a
// strand is swept from where it was to where it is. So the start places must have moved as the
// hair did, or the strands are swept through the shape.
#include <cmath>
#include <cstdint>
#include <cstring>

namespace game {
struct HairShape {
    uint32_t size[3];
    uint32_t kind;
    float at[3];
    uint32_t mask;
    float turn[4]; // x y z w
    float turn_before[4];
    float at_before[3];
    uint32_t flags;
};
static_assert(sizeof(HairShape) == 0x50);

inline bool hair_shape_ok(const HairShape& s) noexcept
{
    float n = 0.0f;
    for (float v : s.turn)
        n += v * v;
    if (!(std::fabs(n - 1.0f) < 0.02f))
        return false;
    for (float v : s.at)
        if (!(std::fabs(v) < 100.0f))
            return false;
    return true;
}

// Unit quaternion of the turn in a 3x4 matrix (rows, the place in the fourth column).
inline void turn_of(const float (&m)[12], float (&q)[4]) noexcept
{
    // The turn within one step is small, so the root is never near zero.
    const float t = 1.0f + m[0] + m[5] + m[10];
    const float w = 0.5f * std::sqrt(t > 0.01f ? t : 0.01f);
    q[0] = (m[9] - m[6]) / (4.0f * w);
    q[1] = (m[2] - m[8]) / (4.0f * w);
    q[2] = (m[4] - m[1]) / (4.0f * w);
    q[3] = w;
    const float n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    for (float& v : q)
        v /= n;
}

// The start of the step for a shape that was at `at`, turned by `b`, seen from the character then.
// `m` takes a place seen from the character before the step to the same place seen from it now.
inline void hair_shape_from(HairShape& s, const float (&at)[3], const float (&b)[4],
                            const float (&m)[12]) noexcept
{
    for (int i = 0; i < 3; ++i)
        s.at_before[i] = m[4 * i] * at[0] + m[4 * i + 1] * at[1] + m[4 * i + 2] * at[2] +
                         m[4 * i + 3];
    float a[4];
    turn_of(m, a);
    s.turn_before[0] = a[3] * b[0] + a[0] * b[3] + a[1] * b[2] - a[2] * b[1];
    s.turn_before[1] = a[3] * b[1] - a[0] * b[2] + a[1] * b[3] + a[2] * b[0];
    s.turn_before[2] = a[3] * b[2] + a[0] * b[1] - a[1] * b[0] + a[2] * b[3];
    s.turn_before[3] = a[3] * b[3] - a[0] * b[0] - a[1] * b[1] - a[2] * b[2];
}

// The same for a shape that did not move against the character.
inline void hair_shape_travel(HairShape& s, const float (&m)[12]) noexcept
{
    hair_shape_from(s, s.at, s.turn, m);
}

// How the character moved, in the form above, from its place now and before: three axes and the
// position, four floats each. False when it is not an unscaled place, or a jump.
inline bool hair_motion(const float (&now)[16], const float (&before)[16], float (&m)[12]) noexcept
{
    for (const auto* p : {&now, &before})
        for (int a = 0; a < 3; ++a) {
            const float* v = *p + 4 * a;
            if (!(std::fabs(v[0] * v[0] + v[1] * v[1] + v[2] * v[2] - 1.0f) < 0.02f))
                return false;
        }
    const float d[3] = {before[12] - now[12], before[13] - now[13], before[14] - now[14]};
    for (int r = 0; r < 3; ++r) {
        const float* v = now + 4 * r;
        for (int c = 0; c < 3; ++c)
            m[4 * r + c] = v[0] * before[4 * c] + v[1] * before[4 * c + 1] + v[2] * before[4 * c + 2];
        m[4 * r + 3] = v[0] * d[0] + v[1] * d[1] + v[2] * d[2];
        if (!(std::fabs(m[4 * r + 3]) < 5.0f) || !(m[5 * r] > 0.7f))
            return false;
    }
    return true;
}

// `total` first, then `m`: the motion over both.
inline void hair_motion_add(float (&total)[12], const float (&m)[12]) noexcept
{
    float o[12];
    for (int r = 0; r < 3; ++r)
        for (int c = 0; c < 4; ++c)
            o[4 * r + c] = m[4 * r] * total[c] + m[4 * r + 1] * total[4 + c] +
                           m[4 * r + 2] * total[8 + c] + (c == 3 ? m[4 * r + 3] : 0.0f);
    std::memcpy(total, o, sizeof total);
}

// How far a hair piece keeps off the solid shapes: byte 2 of the word, in steps of 0.1 / 255 m, from
// the point of a strand on that byte 3 names. The game pushes every point of a strand out of the
// head, but then sets the strand to its length again and does not look at the head after that, so
// points end up inside. With 12 mm they stay out (a replay of the steps with a real list).
// Only for hair that hangs free. A piece that keeps off from its very first point is one that lies
// on the head, such as a braid, and would be lifted off it.
constexpr uint8_t kHairSpacing = 31; // 12.2 mm
inline bool hair_spacing_widen(uint32_t& word) noexcept
{
    const uint32_t has = (word >> 16) & 255, from = word >> 24;
    if (!has || !from || has >= kHairSpacing)
        return false;
    word = (word & 0xFF00'FFFFu) | (uint32_t{kHairSpacing} << 16);
    return true;
}

inline uint16_t hair_half(float v) noexcept // 0.0001 to 1000, which steps are within
{
    int e = 0;
    const float m = std::frexp(v, &e); // v = m * 2^e, m from 0.5
    if (e < -13)
        return static_cast<uint16_t>(std::lround(std::ldexp(v, 24)));
    return static_cast<uint16_t>(((e + 14) << 10) + std::lround((m * 2.0f - 1.0f) * 1024.0f));
}

// Cuts a frame of the hair job (0x50 bytes: the movement as a 3x4 matrix, then the step at +0x3C as
// a half float) down to `part` of its movement in a step of `step` seconds. The wind and gravity
// in it hold per second and stay. False, with the frame untouched, when it is not such a frame.
inline bool hair_frame_part(uint8_t (&data)[0x50], float part, float step) noexcept
{
    float m[12];
    std::memcpy(m, data, sizeof m);
    if (!(part > 0.0f && part <= 1.0f) || !(step >= 0.0005f && step <= 0.1f))
        return false;
    for (int r = 0; r < 3; ++r) {
        const float* v = m + 4 * r;
        const float n = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
        if (!(std::fabs(n - 1.0f) < 0.02f) || !(std::fabs(v[3]) < 20.0f) || !(m[5 * r] > 0.7f))
            return false;
    }
    for (int i = 0; i < 12; ++i) {
        const float still = i % 5 == 0 ? 1.0f : 0.0f;
        m[i] = still + (m[i] - still) * part;
    }
    // Rows at right angles and of length one again.
    const auto dot = [&](int a, int b) {
        return m[4 * a] * m[4 * b] + m[4 * a + 1] * m[4 * b + 1] + m[4 * a + 2] * m[4 * b + 2];
    };
    for (int r = 0; r < 3; ++r) {
        for (int q = 0; q < r; ++q) {
            const float d = dot(r, q);
            for (int c = 0; c < 3; ++c)
                m[4 * r + c] -= d * m[4 * q + c];
        }
        const float n = std::sqrt(dot(r, r));
        for (int c = 0; c < 3; ++c)
            m[4 * r + c] /= n;
    }
    const uint16_t h = hair_half(step);
    std::memcpy(data, m, sizeof m);
    std::memcpy(data + 0x3C, &h, sizeof h);
    return true;
}

// Where the head is, seen from the seat: both are in the list of the same frame, so the vehicle's own
// movement is not in it. False when the list has no head or no seat.
inline bool head_from_seat(const HairShape* s, uint32_t n, float (&out)[3]) noexcept
{
    const HairShape *head = nullptr, *seat = nullptr;
    for (uint32_t i = 0; i < n; ++i) {
        if (s[i].mask == 0x8000)
            head = &s[i]; // the last one
        else if (!seat && s[i].mask == 0x1008'0100 && (s[i].kind & 63) == 6)
            seat = &s[i]; // the first one
    }
    if (!head || !seat)
        return false;
    // The way from the seat to the head, turned back by the seat's own turn.
    const float d[3] = {head->at[0] - seat->at[0], head->at[1] - seat->at[1],
                        head->at[2] - seat->at[2]};
    const float x = -seat->turn[0], y = -seat->turn[1], z = -seat->turn[2], w = seat->turn[3];
    const float t[3] = {2 * (y * d[2] - z * d[1]), 2 * (z * d[0] - x * d[2]),
                        2 * (x * d[1] - y * d[0])};
    out[0] = d[0] + w * t[0] + y * t[2] - z * t[1];
    out[1] = d[1] + w * t[1] + z * t[0] - x * t[2];
    out[2] = d[2] + w * t[2] + x * t[1] - y * t[0];
    return true;
}

// How a point moves over a time: from its first place, along its way, and at its fastest.
struct Sway {
    float first[3]{}, last[3]{};
    float seconds = 0.0f, way = 0.0f, fastest = 0.0f;
    uint32_t n = 0;
    void add(const float (&p)[3], float dt) noexcept
    {
        if (n++) {
            const float d[3] = {p[0] - last[0], p[1] - last[1], p[2] - last[2]};
            const float m = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            way += m;
            seconds += dt;
            if (dt > 0.0f && m / dt > fastest)
                fastest = m / dt;
        } else {
            std::memcpy(first, p, sizeof first);
        }
        std::memcpy(last, p, sizeof last);
    }
    float moved() const noexcept
    {
        const float d[3] = {last[0] - first[0], last[1] - first[1], last[2] - first[2]};
        return std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    }
};

inline float hair_shape_moved(const HairShape& s) noexcept
{
    const float d[3] = {s.at[0] - s.at_before[0], s.at[1] - s.at_before[1],
                        s.at[2] - s.at_before[2]};
    return std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
}
} // namespace game
