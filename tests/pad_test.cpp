// Offline check of the controller logic: button translation, dead zones, presses between
// two camera frames, stale and disconnected controllers, and the choice of input source.
//   cl /std:c++20 /EHsc /W4 /I src tests/pad_test.cpp
#include "input/pad_core.hpp"

#include <cstdio>
#include <limits>

using namespace input;

static int g_failed = 0;
#define CHECK(x)                                              \
    do {                                                      \
        if (!(x)) {                                           \
            ++g_failed;                                       \
            std::printf("line %d failed: %s\n", __LINE__, #x); \
        }                                                     \
    } while (0)

static RawPad raw(uint32_t buttons)
{
    RawPad r;
    r.connected = true;
    r.buttons = buttons;
    return r;
}

int main()
{
    constexpr uint32_t kGameLB = 1u << 2, kGameRB = 1u << 3, kGameL3 = 1u << 9, kGameR3 = 1u << 10,
                       kGameUp = 1u << 12, kGameRight = 1u << 13;

    // Buttons: every game bit except the two trigger bits maps to its own Pad bit.
    uint16_t all = 0;
    for (int i = 0; i < 16; ++i) {
        const uint16_t b = from_game_buttons(1u << i);
        CHECK((i < 2) == (b == 0));
        CHECK((b & (b - 1)) == 0);
        CHECK((all & b) == 0);
        all = static_cast<uint16_t>(all | b);
    }
    CHECK(all == 0xF3FF);
    CHECK(from_game_buttons(kGameL3 | kGameR3) == (button::kL3 | button::kR3));
    CHECK(from_game_buttons(kGameRight) == button::kRight);
    CHECK(from_game_buttons(0xFFFF0000u) == 0);

    // Dead zones.
    CHECK(without_dead_zone(0.2f, 0.2f) == 0);
    CHECK(without_dead_zone(1.0f, 0.2f) == 1.0f);
    CHECK(without_dead_zone(-1.5f, 0.2f) == -1.0f);
    CHECK(std::fabs(without_dead_zone(0.6f, 0.2f) - 0.5f) < 1e-6f);
    CHECK(without_dead_zone(std::numeric_limits<float>::quiet_NaN(), 0.2f) == 0);

    { // A press is reported once, and holding it reports nothing new.
        PadFeed f;
        f.publish(raw(0), 0);
        CHECK(f.take(0).pressed == 0);
        f.publish(raw(kGameRB), 16);
        Pad p = f.take(16);
        CHECK(p.connected && p.pressed == button::kRB && p.held == button::kRB);
        f.publish(raw(kGameRB), 32);
        p = f.take(32);
        CHECK(p.pressed == 0 && p.held == button::kRB);
    }
    { // A tap that starts and ends between two takes is not lost, and does not stick.
        PadFeed f;
        f.publish(raw(kGameR3), 0);
        (void)f.take(0);
        f.publish(raw(kGameR3 | kGameUp), 10);
        f.publish(raw(kGameR3), 20);
        Pad p = f.take(30);
        CHECK(p.pressed == button::kUp && p.held == (button::kR3 | button::kUp));
        f.publish(raw(kGameR3), 40);
        p = f.take(40);
        CHECK(p.pressed == 0 && p.held == button::kR3);
    }
    { // Presses made while nobody was reading (photo mode closed) are dropped.
        PadFeed f;
        f.publish(raw(0), 0);
        (void)f.take(0);
        f.publish(raw(kGameLB), 100);
        f.publish(raw(0), 200);
        f.publish(raw(0), 5000);
        const Pad p = f.take(5000);
        CHECK(p.connected && p.pressed == 0 && p.held == 0);
    }
    { // Unplugged while held: everything is released, sticks included.
        PadFeed f;
        RawPad r = raw(kGameL3);
        r.lx = 1;
        r.rt = 1;
        f.publish(r, 0);
        CHECK(is_active(f.take(0)));
        f.publish(RawPad{}, 16);
        const Pad p = f.take(16);
        CHECK(!p.connected && !is_active(p) && p.pressed == 0);
    }
    { // The game stops updating: nothing stays held, and resuming is not a new press.
        PadFeed f;
        f.publish(raw(kGameRB), 0);
        (void)f.take(0);
        CHECK(!is_active(f.take(PadFeed::kStaleMs + 1)));
        f.publish(raw(kGameRB), 600);
        const Pad p = f.take(600);
        CHECK(p.held == button::kRB && p.pressed == 0);
    }
    { // A feed never published is not connected.
        PadFeed f;
        CHECK(!f.connected(0) && !f.take(0).connected);
    }

    { // No hook: always the system API.
        SourcePicker s;
        CHECK(!s.use_game(false, false, true) && s.needs_system(false));
    }
    { // The game's input answers: used from the start and kept.
        SourcePicker s;
        CHECK(s.use_game(true, false, true)); // the system may see the press a frame earlier
        CHECK(s.use_game(true, true, true));
        CHECK(!s.needs_system(true));
        for (int i = 0; i < 100; ++i)
            CHECK(s.use_game(true, false, true));
    }
    { // The game's input stays silent while a controller is used: fall back, then recover.
        SourcePicker s;
        for (int i = 0; i < 100; ++i)
            CHECK(s.use_game(true, false, false)); // idle is not silence
        for (int i = 0; i < SourcePicker::kSilentFrames; ++i)
            (void)s.use_game(true, false, true);
        CHECK(!s.use_game(true, false, false));
        CHECK(s.use_game(true, true, false));
    }

    // The settings overlay holds the whole controller; what it hid stays hidden until let go.
    {
        using G = PadGate;
        constexpr uint32_t kB = 1u << 5, kLeftTriggerBit = 1u;
        PadGate g;
        CHECK(g.hide(kB, true, 0, 1000).buttons == 0);     // photo mode's camera never ran
        CHECK(!g.hide(kB, true, 100, 1000).analog);        // or stopped
        CHECK(g.hide(kB, false, 1000, 1000).buttons == 0); // overlay closed
        CHECK(g.hide(G::kR3 | G::kView, false, 1000, 1000).buttons == G::kView); // the way in
        CHECK(g.hide(G::kR3 | G::kView, true, 1000, 1010).buttons == (G::kR3 | G::kView));
        CHECK(g.hide(0, true, 1000, 1015).analog);
        CHECK(g.hide(kB | kGameL3 | kLeftTriggerBit, true, 1010, 1020).buttons ==
              (kB | kGameL3 | kLeftTriggerBit));
        CHECK(g.hide(kB, false, 1020, 1030).buttons == kB); // closed by it, still down
        CHECK(!g.hide(kB, false, 1025, 1035).analog);
        CHECK(g.hide(0, false, 1030, 1040).buttons == 0);
        CHECK(g.hide(kB, false, 1040, 1050).buttons == 0);
    }

    std::printf(g_failed ? "%d checks failed\n" : "all checks passed\n", g_failed);
    return g_failed ? 1 : 0;
}
