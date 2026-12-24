// Offline check of the settings overlay: its cursor, and that nothing it draws leaves its
// panel. With a folder as argument it also writes each page as an SVG picture there.
//   cl /std:c++20 /EHsc /W4 /I src /I <vise-sdk>/include tests/overlay_test.cpp
#include "check.hpp"
#include "studio/overlay_core.hpp"
#include "studio/overlay_draw.hpp"

#include <cstring>
#include <fstream>

using namespace studio;
using core::kSettingCount;
using input::Pad;
namespace b = input::button;

static Pad pad(uint16_t held, uint16_t pressed = 0)
{
    Pad p;
    p.connected = true;
    p.held = held;
    p.pressed = pressed;
    return p;
}

struct Canvas {
    std::string svg;
    float x0 = 1e9f, y0 = 1e9f, x1 = 0, y1 = 0; // the first rectangle: the panel
    bool have = false, outside = false;
    int old_text = 0, sharp_text = 0, gradients = 0;
    void box(float x, float y, float w, float h)
    {
        if (!have) {
            have = true;
            x0 = x, y0 = y, x1 = x + w, y1 = y + h;
        } else if (x < x0 - 1 || y < y0 - 1 || x + w > x1 + 1 || y + h > y1 + 1) {
            outside = true;
        }
    }
};
static float text_width(vise_str_view_t t, float scale) { return static_cast<float>(t.len) * 7.0f * scale; }

static std::string escaped(vise_str_view_t s)
{
    std::string body;
    for (size_t i = 0; i < s.len; ++i)
        body += s.data[i] == '<' ? "&lt;" : s.data[i] == '>' ? "&gt;" : std::string(1, s.data[i]);
    return body;
}
static float px_width(vise_str_view_t t, float px, int32_t weight)
{
    return static_cast<float>(t.len) * px * (weight ? 0.56f : 0.52f);
}

// `size` is what the host says its table holds; what lies beyond it must never be called.
static DrawApi api(Canvas& c, float w, float h, size_t size)
{
    DrawApi d{};
    d.size = static_cast<uint32_t>(size);
    d.ctx = &c;
    d.viewport_width = w;
    d.viewport_height = h;
    d.draw_rect = [](void* ctx, float x, float y, float rw, float rh, float r, float g, float bl,
                     float a, float round) {
        auto& cv = *static_cast<Canvas*>(ctx);
        cv.box(x, y, rw, rh);
        char t[256];
        std::snprintf(t, sizeof t, "<rect x='%.1f' y='%.1f' width='%.1f' height='%.1f' fill='rgb(%d,%d,%d)' fill-opacity='%.2f' rx='%.1f'/>\n",
                      x, y, rw, rh, int(r * 255), int(g * 255), int(bl * 255), a, round);
        cv.svg += t;
    };
    d.measure_text = [](void*, vise_str_view_t t, float s, float* ow, float* oh) {
        *ow = text_width(t, s);
        *oh = 13 * s;
    };
    d.draw_text = [](void* ctx, float x, float y, vise_str_view_t s, float scale, float r, float g,
                     float bl, float a, int32_t align) {
        auto& cv = *static_cast<Canvas*>(ctx);
        const float tw = text_width(s, scale);
        cv.box(align == VISE_TEXT_ALIGN_RIGHT ? x - tw : x, y, tw, 13 * scale);
        const std::string body = escaped(s);
        ++cv.old_text;
        char t[320];
        std::snprintf(t, sizeof t, "<text xml:space='preserve' x='%.1f' y='%.1f' font-size='%.1f' text-anchor='%s' textLength='%.1f' lengthAdjust='spacingAndGlyphs' fill='rgb(%d,%d,%d)' fill-opacity='%.2f'>",
                      x, y + 10.5f * scale, 13 * scale, align == VISE_TEXT_ALIGN_RIGHT ? "end" : "start",
                      tw, int(r * 255), int(g * 255), int(bl * 255), a);
        cv.svg += t + body + "</text>\n";
    };
    // Set even for an older host, where calling them must show up as a failure.
    d.measure_text_px = [](void* ctx, vise_str_view_t t, float px, int32_t weight, float* ow, float* oh) {
        ++static_cast<Canvas*>(ctx)->sharp_text;
        *ow = px_width(t, px, weight);
        *oh = px;
    };
    d.draw_text_px = [](void* ctx, float x, float y, vise_str_view_t s, float px, int32_t weight,
                        float r, float g, float bl, float a, int32_t align) {
        auto& cv = *static_cast<Canvas*>(ctx);
        ++cv.sharp_text;
        const float tw = px_width(s, px, weight);
        cv.box(align == VISE_TEXT_ALIGN_RIGHT ? x - tw : x, y, tw, px);
        char t[320];
        std::snprintf(t, sizeof t, "<text xml:space='preserve' x='%.1f' y='%.1f' font-size='%.1f' font-weight='%d' text-anchor='%s' fill='rgb(%d,%d,%d)' fill-opacity='%.2f'>",
                      x, y + 0.8f * px, px, 400 + weight * 150, align == VISE_TEXT_ALIGN_RIGHT ? "end" : "start",
                      int(r * 255), int(g * 255), int(bl * 255), a);
        cv.svg += t + escaped(s) + "</text>\n";
    };
    d.draw_rect_gradient = [](void* ctx, float x, float y, float rw, float rh, float r0, float g0,
                              float b0, float a0, float r1, float g1, float b1, float a1, int32_t dir) {
        auto& cv = *static_cast<Canvas*>(ctx);
        cv.box(x, y, rw, rh);
        const int id = ++cv.gradients;
        char t[640];
        std::snprintf(t, sizeof t, "<linearGradient id='g%d' x2='%d' y2='%d'><stop stop-color='rgb(%d,%d,%d)' stop-opacity='%.2f'/><stop offset='1' stop-color='rgb(%d,%d,%d)' stop-opacity='%.2f'/></linearGradient><rect x='%.1f' y='%.1f' width='%.1f' height='%.1f' fill='url(#g%d)'/>\n",
                      id, dir == kAcross, dir == kDown, int(r0 * 255), int(g0 * 255), int(b0 * 255), a0,
                      int(r1 * 255), int(g1 * 255), int(b1 * 255), a1, x, y, rw, rh, id);
        cv.svg += t;
    };
    return d;
}

int main(int argc, char** argv)
{
    // Cursor: one step per press, repeat while held, round at the ends.
    OverlayNav n;
    n.open(pad(b::kDown)); // still held from before
    CHECK(n.frame(pad(b::kDown, b::kDown), 0).change == 0 && n.row() == 0);
    (void)n.frame(pad(0), 10);
    (void)n.frame(pad(b::kDown, b::kDown), 20);
    CHECK(n.row() == 1);
    (void)n.frame(pad(b::kDown), 300);
    CHECK(n.row() == 1);
    (void)n.frame(pad(b::kDown), 430);
    (void)n.frame(pad(b::kDown), 450);
    CHECK(n.row() == 2);
    (void)n.frame(pad(0), 460);
    (void)n.frame(pad(0), 2000);
    CHECK(n.row() == 2);
    for (int i = 0; i < 3; ++i) {
        (void)n.frame(pad(b::kUp, b::kUp), 2100 + i * 20);
        (void)n.frame(pad(0), 2110 + i * 20);
    }
    CHECK(n.row() == static_cast<int>(kSettingCount) - 1);
    // Bumpers go to the first row of the next page, from the last one round to the first.
    (void)n.frame(pad(b::kRB, b::kRB), 3000);
    CHECK(n.row() == 0);
    (void)n.frame(pad(b::kLB, b::kLB), 3010);
    CHECK(core::kSettings[n.row()].page == core::Page::System &&
          core::kSettings[n.row() - 1].page != core::Page::System);
    // Changing.
    (void)n.frame(pad(0), 3020);
    CHECK(n.frame(pad(b::kLeft, b::kLeft), 3030).change == -1);
    CHECK(n.frame(pad(0), 3040).change == 0);
    CHECK(n.frame(pad(b::kX, b::kX), 3050).reset);
    CHECK(n.frame(pad(b::kA, b::kA), 4000).change == 1);
    CHECK(n.frame(pad(b::kA), 5400).change == 0);
    CHECK(n.frame(pad(b::kB, b::kB), 6000).close);

    // Drawing, on ordinary, small, 4K and very wide screens, on hosts with the newest drawing
    // functions, with sharp text only, and with neither.
    const float sizes[][2] = {{1920, 1080}, {1280, 720}, {3840, 2160}, {5120, 1440}, {1280, 800}};
    const size_t hosts[] = {kDrawBase, kDrawTextPx, kDrawGradient};
    for (const size_t host : hosts)
        for (const auto& s : sizes)
            for (size_t row = 0; row < kSettingCount; ++row)
                for (const bool key : {false, true}) {
                    Canvas c;
                    const DrawApi d = api(c, s[0], s[1], host);
                    OverlayView v;
                    v.row = static_cast<int>(row);
                    v.keyboard = key;
                    for (size_t i = 0; i < kSettingCount; ++i)
                        v.values[i] = v.at_start[i] = v.opened[i] = core::kSettings[i].def;
                    v.values[static_cast<size_t>(core::Setting::Look)] = static_cast<int>(row) % core::kLookCount;
                    if (row >= static_cast<size_t>(core::Setting::WorldPool))
                        v.values[static_cast<size_t>(core::Setting::WorldPool)] = 150;
                    OverlayPainter(d).draw(v);
                    CHECK(!c.outside);
                    CHECK(c.x0 >= 0 && c.y0 >= 0 && c.x1 <= s[0] && c.y1 <= s[1]);
                    CHECK((c.sharp_text > 0) == (host >= kDrawTextPx));
                    CHECK((c.old_text > 0) == (host < kDrawTextPx));
                    CHECK((c.gradients > 0) == (host >= kDrawGradient));
                    if (argc > 1 && s[0] == 1920 && !key && host != kDrawTextPx)
                        std::ofstream(std::string(argv[1]) + (host == kDrawBase ? "/old" : "/row") +
                                      std::to_string(row) + ".svg")
                            << "<svg xmlns='http://www.w3.org/2000/svg' width='1920' height='1080' font-family='Segoe UI'>"
                               "<rect width='1920' height='1080' fill='#5b7f95'/>" << c.svg << "</svg>";
                }

    std::printf(g_failed ? "%d checks failed\n" : "overlay: all checks passed\n", g_failed);
    return g_failed != 0;
}
