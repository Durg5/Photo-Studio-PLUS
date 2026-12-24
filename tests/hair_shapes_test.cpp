// Offline check of where hair's solid shapes start a step.
//   cl /std:c++20 /EHsc /W4 /I src tests/hair_shapes_test.cpp
#include <utility>

#include "check.hpp"
#include "game/hair_shapes.hpp"

using game::HairShape;

namespace {
void turn(const float (&q)[4], const float (&v)[3], float (&o)[3])
{
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    o[0] = (1 - 2 * (y * y + z * z)) * v[0] + 2 * (x * y - z * w) * v[1] + 2 * (x * z + y * w) * v[2];
    o[1] = 2 * (x * y + z * w) * v[0] + (1 - 2 * (x * x + z * z)) * v[1] + 2 * (y * z - x * w) * v[2];
    o[2] = 2 * (x * z - y * w) * v[0] + 2 * (y * z + x * w) * v[1] + (1 - 2 * (x * x + y * y)) * v[2];
}
bool near_to(float a, float b) { return std::fabs(a - b) < 1e-4f; }
} // namespace

int main()
{
    // A headrest listed as standing still while the car drives 1.66 m in the step.
    HairShape s{};
    s.at[1] = -0.509f;
    s.at[2] = 0.677f;
    s.turn[0] = 0.5f; s.turn[1] = -0.5f; s.turn[2] = -0.5f; s.turn[3] = 0.5f;
    for (int i = 0; i < 3; ++i) s.at_before[i] = s.at[i];
    CHECK(game::hair_shape_ok(s));
    CHECK(game::hair_shape_moved(s) == 0.0f);
    const float ahead[12] = {1, 0, 0, 0.002f, 0, 1, 0, -1.66f, 0, 0, 1, 0.03f};
    game::hair_shape_travel(s, ahead);
    CHECK(near_to(s.at_before[0], 0.002f) && near_to(s.at_before[1], -2.169f) &&
          near_to(s.at_before[2], 0.707f));
    for (int i = 0; i < 4; ++i) CHECK(near_to(s.turn_before[i], s.turn[i]));
    CHECK(s.at[1] == -0.509f && s.turn[1] == -0.5f);

    // In a bend: a point of the shape starts where the character's movement puts it.
    const float c = std::cos(0.05f), n = std::sin(0.05f);
    const float bend[12] = {c, -n, 0, 0.04f, n, c, 0, -1.4f, 0, 0, 1, 0};
    game::hair_shape_travel(s, bend);
    const float corner[3] = {0.068f, 0.117f, 0.126f};
    float now[3], before[3];
    turn(s.turn, corner, now);
    turn(s.turn_before, corner, before);
    for (int i = 0; i < 3; ++i) {
        const float p[3] = {now[0] + s.at[0], now[1] + s.at[1], now[2] + s.at[2]};
        CHECK(near_to(before[i] + s.at_before[i], bend[4 * i] * p[0] + bend[4 * i + 1] * p[1] +
                                                      bend[4 * i + 2] * p[2] + bend[4 * i + 3]));
    }

    {
        // On foot: the motion is the one that takes a place seen from the character before to the same
        // place seen from it now, and two passes add up to one over both.
        const auto place = [](float turn_z, float x, float y, float z, float (&o)[16]) {
            const float v[16] = {std::cos(turn_z), std::sin(turn_z), 0, 0, -std::sin(turn_z),
                                 std::cos(turn_z), 0, 0, 0, 0, 1, 0, x, y, z, 1};
            std::memcpy(o, v, sizeof o);
        };
        const auto to_world = [](const float (&m)[16], const float (&p)[3], float (&o)[3]) {
            for (int i = 0; i < 3; ++i)
                o[i] = m[i] * p[0] + m[4 + i] * p[1] + m[8 + i] * p[2] + m[12 + i];
        };
        const float no_place[16]{};
        float p0[16], p1[16], p2[16], m1[12], m2[12], both[12];
        place(0.30f, 10.0f, 20.0f, 3.0f, p0);
        place(0.33f, 10.02f, 20.05f, 3.0f, p1);
        place(0.37f, 10.05f, 20.09f, 3.01f, p2);
        CHECK(game::hair_motion(p1, p0, m1) && game::hair_motion(p2, p1, m2) &&
              game::hair_motion(p2, p0, both));
        game::hair_motion_add(m1, m2);
        for (int i = 0; i < 12; ++i) CHECK(near_to(m1[i], both[i]));
        const float then[3] = {0.1f, -0.2f, 1.6f};
        float seen_now[3], w0[3], w2[3];
        for (int i = 0; i < 3; ++i)
            seen_now[i] = both[4 * i] * then[0] + both[4 * i + 1] * then[1] + both[4 * i + 2] * then[2] +
                          both[4 * i + 3];
        to_world(p0, then, w0);
        to_world(p2, seen_now, w2);
        for (int i = 0; i < 3; ++i) CHECK(near_to(w0[i], w2[i]));
        place(0.37f, 30.0f, 20.0f, 3.0f, p2);
        CHECK(!game::hair_motion(p2, p1, m2)); // a jump
        CHECK(!game::hair_motion(p2, no_place, m2)); // no place at all
        // A head that turned on a still body starts its step where it was.
        const float still_body[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
        const float head_was[3] = {0.0f, 0.02f, 1.6f}, turn_was[4] = {0, 0, 0.1f, 0.995f};
        game::hair_shape_from(s, head_was, turn_was, still_body);
        for (int i = 0; i < 3; ++i) CHECK(near_to(s.at_before[i], head_was[i]));
        CHECK(near_to(s.turn_before[2], 0.1f) && near_to(s.turn_before[3], 0.995f));
    }

    // Loose hair keeps further off; hair that lies on the head, or has no spacing, does not.
    uint32_t word = 0x030D'0DE7;
    CHECK(game::hair_spacing_widen(word) && word == 0x031F'0DE7);
    CHECK(!game::hair_spacing_widen(word)); // once
    for (const uint32_t v : {0x0016'0CBFu, 0x0008'0DE7u, 0x0229'0DE7u, 0x0000'00B3u, 0x0100'0AE6u}) {
        word = v;
        CHECK(!game::hair_spacing_widen(word) && word == v);
    }

    // A frame cut into parts: together they move the hair as the whole frame does.
    const float a = 0.02f;
    const float whole[12] = {std::cos(a), -std::sin(a), 0, 0.03f, std::sin(a), std::cos(a), 0,
                             -1.45f, 0, 0, 1, 0.01f};
    uint8_t frame[0x50];
    std::memset(frame, 0x5A, sizeof frame);
    std::memcpy(frame, whole, sizeof whole);
    uint8_t part[0x50];
    float turned = 0.0f, along = 0.0f;
    for (int i = 0; i < 4; ++i) {
        std::memcpy(part, frame, sizeof part);
        CHECK(game::hair_frame_part(part, 0.25f, 0.0095f));
        float m[12];
        std::memcpy(m, part, sizeof m);
        turned += std::atan2(m[4], m[0]);
        along += m[7];
        CHECK(near_to(m[0] * m[0] + m[1] * m[1] + m[2] * m[2], 1.0f));
        CHECK(near_to(m[0] * m[4] + m[1] * m[5] + m[2] * m[6], 0.0f));
        uint16_t h = 0;
        std::memcpy(&h, part + 0x3C, 2);
        const float back = std::ldexp(1.0f + (h & 1023) / 1024.0f, (h >> 10) - 15);
        CHECK(std::fabs(back - 0.0095f) < 1e-5f);
        CHECK(part[0x30] == 0x5A && part[0x3E] == 0x5A && part[0x4F] == 0x5A); // wind, gravity
    }
    CHECK(near_to(turned, a) && near_to(along, -1.45f));
    for (const float v : {1.0f / 3000, 0.0039f, 0.03125f, 0.0385f, 0.0312499f}) {
        const uint16_t h = game::hair_half(v);
        CHECK(std::fabs(std::ldexp(1.0f + (h & 1023) / 1024.0f, (h >> 10) - 15) / v - 1.0f) < 0.001f);
    }
    std::memcpy(part, frame, sizeof part);
    CHECK(!game::hair_frame_part(part, 1.5f, 0.01f) && !game::hair_frame_part(part, 0.5f, 0.0f));
    CHECK(!game::hair_frame_part(part, NAN, 0.01f) && std::memcmp(part, frame, sizeof part) == 0);
    std::memset(part, 0, sizeof part);
    CHECK(!game::hair_frame_part(part, 0.5f, 0.01f));

    // The head seen from the seat stays the same when the character turns, and shows a sway.
    HairShape list[3]{s, s, s};
    list[0].mask = 0x1008'0100; list[0].kind = 6;
    list[1].mask = 0x1'0000;
    list[2].mask = 0x8000; list[2].kind = 4;
    list[2].at[0] = 0.044f; list[2].at[1] = -0.102f; list[2].at[2] = 0.666f;
    float p0[3], p1[3];
    CHECK(game::head_from_seat(list, 3, p0));
    float seat_turn[3];
    turn(list[0].turn, p0, seat_turn); // and back again
    for (int i = 0; i < 3; ++i) CHECK(near_to(seat_turn[i], list[2].at[i] - list[0].at[i]));
    HairShape round[3]{list[0], list[1], list[2]};
    for (HairShape& t : round) { // the whole list from another place and direction
        game::hair_shape_travel(t, bend);
        std::memcpy(t.at, t.at_before, sizeof t.at);
        std::memcpy(t.turn, t.turn_before, sizeof t.turn);
    }
    CHECK(game::head_from_seat(round, 3, p1));
    for (int i = 0; i < 3; ++i) CHECK(near_to(p0[i], p1[i]));
    game::Sway sway;
    sway.add(p0, 0.5f);
    list[2].at[2] += 0.03f;
    CHECK(game::head_from_seat(list, 3, p1));
    sway.add(p1, 0.1f);
    sway.add(p0, 0.1f);
    CHECK(near_to(sway.way, 0.06f) && near_to(sway.moved(), 0.0f) && near_to(sway.seconds, 0.2f) &&
          std::fabs(sway.fastest - 0.3f) < 1e-3f);
    CHECK(!game::head_from_seat(list, 2, p1) && !game::head_from_seat(list + 1, 2, p1));

    // Anything that is not a list of shapes is left alone.
    HairShape bad{};
    CHECK(!game::hair_shape_ok(bad));
    bad = s;
    bad.at[0] = NAN;
    CHECK(!game::hair_shape_ok(bad));
    if (!g_failed)
        std::puts("hair shapes: ok");
    return g_failed;
}
