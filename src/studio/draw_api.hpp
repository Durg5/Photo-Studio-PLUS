#pragma once

// The host's drawing table with the functions newer hosts added at its end. The plugin is
// built against an older kit on purpose, so it still loads on hosts without them; each group
// may only be called when the table the host passes is large enough to hold it.

#include <vise.h>

#include <cstddef>

namespace studio {

#if VISE_ABI_MINOR >= 8
using DrawApi = vise_draw_api_v1; // the kit has them itself
#else
struct DrawApi : vise_draw_api_v1 {
    // ABI 1.8: text at an exact pixel size and weight.
    void(VISE_CALL* draw_text_px)(void* ctx, float x, float y, vise_str_view_t text, float size_px,
                                  int32_t weight, float r, float g, float b, float a, int32_t align);
    void(VISE_CALL* measure_text_px)(void* ctx, vise_str_view_t text, float size_px, int32_t weight,
                                     float* w, float* h);
    // ABI 1.10: a rectangle running from one colour to another. Six more functions follow it
    // that are not used here; the host adds a version's functions all at once.
    void(VISE_CALL* draw_rect_gradient)(void* ctx, float x, float y, float w, float h, float r0,
                                        float g0, float b0, float a0, float r1, float g1, float b1,
                                        float a1, int32_t direction);
};
// The added functions start where the kit's table ends.
static_assert(sizeof(DrawApi) == sizeof(vise_draw_api_v1) + 3 * sizeof(void*));
#endif

inline constexpr size_t kDrawBase = offsetof(vise_draw_api_v1, measure_text) + sizeof(void*);
inline constexpr size_t kDrawTextPx = kDrawBase + 2 * sizeof(void*);
inline constexpr size_t kDrawGradient = kDrawTextPx + 7 * sizeof(void*);

enum Weight : int32_t { kRegular = 0, kSemibold = 1, kBold = 2 };
enum Direction : int32_t { kAcross = 0, kDown = 1 };

} // namespace studio
