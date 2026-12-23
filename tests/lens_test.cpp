// Offline test for game/lens_math.hpp: slider positions to distances and back, the readout,
// and the autofocus hand-over, played against a stand-in for the photo-mode script.
//   cl /std:c++20 /EHsc /W4 /Isrc tests/lens_test.cpp

#include "game/lens_math.hpp"

#include <cstdio>

using namespace game::lens;

static int fails = 0;
#define CHECK(c) ((c) ? (void)0 : (++fails, (void)std::printf("line %d: %s\n", __LINE__, #c)))

static bool near_to(float a, float b, float rel) { return std::fabs(a - b) <= rel * std::fabs(b); }

// The script as its code reads: a row with a step, its own settings, a held press that
// repeats, a full send on any change, and rows put at a hundredth as their tab is built.
struct Script {
    FocusLink link;
    FocusCurve curve = focus_curve(1000);
    float copy = 0; // its focus setting
    float real = 0; // what the game got
    int row = 0;
    float shown = 0;

    void open(float metres)
    {
        link.open(curve.slider(metres));
        copy = real = curve.slider(metres);
        build();
    }
    void show() { shown = link.row_metres(row, curve); }
    void build()
    {
        row = static_cast<int>(std::lround(copy * 100));
        show();
    }
    void send() { copy = real = link.on_push(copy); }
    void autofocus(float metres)
    {
        link.arm(curve.slider(metres), real);
        real = curve.slider(metres);
    }
    void press(int dir, int ticks, bool text_first = false)
    {
        for (int i = 0; i < ticks; ++i) {
            const float held = std::min(static_cast<float>(i) * 0.0233f, 1.0f);
            const float steps = 1.0f + 99.0f * held * held;
            const float by = link.on_tick(held, steps) * static_cast<float>(dir);
            const int to = std::clamp(row + static_cast<int>(std::lround(by)), 0, kFocusSteps);
            if (to == row)
                continue;
            row = to;
            if (text_first)
                show();
            copy = static_cast<float>(row) / kFocusSteps;
            send();
            if (text_first)
                CHECK(near_to(shown, metres(), 0.005f));
            show();
            CHECK(near_to(shown, metres(), 0.005f));
        }
    }
    float metres() const { return curve.metres(real); }
};

static void curves()
{
    const FocusCurve stock = focus_curve(0);
    CHECK(!stock.wide && stock.metres(0) == 0.2f && stock.metres(1) == 20.0f);
    CHECK(near_to(stock.metres(0.5f), 10.1f, 1e-5f));
    CHECK(!focus_curve(20).wide);
    const FocusCurve wide = focus_curve(1000);
    CHECK(wide.wide && near_to(wide.metres(0), 0.2f, 1e-6f) && wide.metres(1) == 1000.0f);
    CHECK(near_to(wide.metres(-3), 0.2f, 1e-6f) && wide.metres(7) == 1000.0f);
    CHECK(near_to(wide.metres(std::nanf("")), 0.2f, 1e-6f));
    CHECK(wide.slider(0.1f) == 0 && wide.slider(5000) == 1 && wide.slider(std::nanf("")) == 0);
    for (const FocusCurve& c : {stock, wide})
        for (int i = 0; i <= kFocusSteps; ++i) {
            const float t = static_cast<float>(i) / kFocusSteps;
            CHECK(std::fabs(c.slider(c.metres(t)) - t) < 2e-5f);
            CHECK(i == 0 || c.metres(t) > c.metres(static_cast<float>(i - 1) / kFocusSteps));
        }
    for (const float m : {0.35f, 2.0f, 20.0f, 80.0f, 300.0f, 999.0f})
        CHECK(near_to(wide.metres(wide.slider(m)), m, 1e-4f));
    std::printf("80 m: slider %.4f; one step there %.2f m, at 2 m %.3f m (stock %.3f m)\n",
                wide.slider(80), wide.metres(wide.slider(80) + 0.001f) - 80,
                wide.metres(wide.slider(2) + 0.001f) - 2, 19.8f / 1000);
}

static void readout()
{
    // The script's sum, over every step: the number has to name the step it came from.
    for (int i = 0; i <= kFocusSteps; ++i) {
        const float t = static_cast<float>(i) / kFocusSteps;
        const float s = std::round((kReadoutLo + (kReadoutHi - kReadoutLo) * t) * 100.0f) / 100.0f;
        CHECK(readout_step(s) == i);
    }
    CHECK(readout_step(20.0f) == -1 && readout_step(1000.0f) == -1 && readout_step(1e9f) == -1);
    CHECK(shown_metres(1.2345f, true) == 1.23f && shown_metres(80.04f, true) == 80.0f);
    CHECK(shown_metres(312.4f, true) == 312.0f && near_to(shown_metres(12.345f, false), 12.35f, 1e-3f));
}

static void aperture()
{
    const ApertureCurve c{1.0f, 11.0f, 100.0f, 0.9f};
    CHECK(c.f_number(0) == 1.0f && c.f_number(1) == 100.0f && c.slider(100) == 1.0f);
    for (const float f : {1.0f, 1.4f, 2.8f, 5.6f, 11.0f})
        CHECK(near_to(c.f_number(c.slider(f)), f, 1e-3f));
}

static void handover()
{
    { // Autofocus, then Aperture, again and again: the focus stays.
        Script s;
        s.open(5);
        s.send();
        s.autofocus(80);
        for (int i = 0; i < 5; ++i) {
            s.send();
            CHECK(near_to(s.metres(), 80, 1e-3f));
        }
        CHECK(s.link.healed() == 1);
        s.autofocus(150);
        s.autofocus(200);
        s.send();
        s.send();
        CHECK(near_to(s.metres(), 200, 1e-3f) && s.link.healed() == 2);
    }
    for (const bool text_first : {false, true})
        for (const int dir : {-1, 1})
            for (const float af : {0.21f, 0.6f, 5.0f, 80.0f, 700.0f, 1000.0f}) {
                Script s; // opened, autofocused, then the row is nudged
                s.open(3);
                CHECK(near_to(s.shown, 3, 1e-3f));
                s.autofocus(af);
                s.press(dir, 1, text_first);
                CHECK(near_to(s.metres(), af, 0.01f));
                s.press(dir, 5, text_first);
                CHECK(near_to(s.metres(), af, 0.08f));
                CHECK(s.link.aligned() && std::fabs(s.real * kFocusSteps - s.row) < 0.02f);
                const float kept = s.metres(); // leave the tab and come back
                s.build();
                CHECK(near_to(s.shown, kept, 1e-3f));
                s.press(dir, 1, text_first);
                CHECK(near_to(s.metres(), kept, 0.01f));
                s.press(-dir, 45, text_first); // and a long run to the other end
                CHECK(s.row == (dir < 0 ? kFocusSteps : 0) && s.link.aligned());
            }
    { // The game sets a focus itself: taken as is.
        Script s;
        s.open(3);
        s.copy = 0.43217f;
        s.send();
        CHECK(s.real == 0.43217f);
    }
    { // Nothing known: hands off.
        FocusLink l;
        CHECK(l.on_push(0.25f) == 0.25f && l.on_tick(0.5f, 7) == 7);
    }
}

int main()
{
    curves();
    readout();
    aperture();
    handover();
    std::printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails ? 1 : 0;
}
