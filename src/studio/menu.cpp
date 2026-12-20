#include "studio/menu.hpp"

#include "capture/grab.hpp"
#include "core/hooks.hpp"
#include "core/image.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"
#include "game/camera.hpp"
#include "game/photo_mode.hpp"
#include "game/text_label.hpp"

#include <windows.h>

#include <xinput.h>

#include <atomic>
#include <intrin.h>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <cstring>
#include <span>

namespace studio {
namespace {

// The base class's "clear and refill" vfunc; every list-like widget's own vfunc ends by
// calling it with the widget as `this`.
constexpr uint32_t kRefillRva = 0x019E'9490;
inline constexpr uint8_t kRefillBytes[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54,
                                           0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x28};

// Widget layout (same offsets as the text label module).
constexpr uint32_t kOffParent = 0x070;
constexpr uint32_t kOffCount = 0x16C;
constexpr uint32_t kOffChildren = 0x170;
constexpr uint32_t kOffLabel = 0x198;
constexpr uint32_t kOffLabel2 = 0x19C;
constexpr uint32_t kTextVtable = 0x061A'2C90;

using RefillFn = void(void* self);
RefillFn* g_refill_orig = nullptr;

// What the hook saw, handed to the fiber through a small lock-free ring of records.
struct Seen {
    uint32_t vtable;    // the refilling widget's class
    uint32_t parent;    // its parent's class
    uint32_t count;     // children after the refill
    uint32_t texts;     // how many of the first few children are text widgets
    uint32_t labels[4]; // label keys of those text children
    // Per first-four children: its class, and the first text found in it (itself or a
    // child or grandchild) with both of its keys (+0x198 label, +0x19C second key).
    uint32_t child_vt[4];
    uint32_t key1[4];
    uint32_t key2[4];
};
constexpr uint32_t kRing = 16;
Seen g_ring[kRing]{};
std::atomic<uint32_t> g_refill_seq{0}; // slots handed out
std::atomic<uint32_t> g_ring_at{0};    // records published to the fiber
std::atomic<uint64_t> g_refills{0};

// Reads a dword; 0 when it faults.
uint32_t peek(uintptr_t at) noexcept
{
    const auto v = core::read<uint32_t>(at);
    return v ? *v : 0;
}

uintptr_t peek_ptr(uintptr_t at) noexcept
{
    const auto v = core::read<uintptr_t>(at);
    return v ? *v : 0;
}

uint32_t rva_of(uintptr_t at) noexcept
{
    const core::Image& img = core::image();
    if (!at || at < img.base || at - img.base >= img.size)
        return 0;
    return static_cast<uint32_t>(at - img.base);
}

// First text widget at or under `w`, up to two levels down.
uintptr_t find_text(uintptr_t w, int depth) noexcept
{
    if (!w)
        return 0;
    if (rva_of(peek_ptr(w)) == kTextVtable)
        return w;
    if (depth == 0)
        return 0;
    const uint32_t n = peek(w + kOffCount);
    const uintptr_t kids = peek_ptr(w + kOffChildren);
    for (uint32_t i = 0; kids && i < n && i < 8; ++i)
        if (const uintptr_t t = find_text(peek_ptr(kids + i * sizeof(uintptr_t)), depth - 1))
            return t;
    return 0;
}

void observe(void* self) noexcept
{
    const auto w = reinterpret_cast<uintptr_t>(self);
    const uint32_t vtable = rva_of(peek_ptr(w));
    const uintptr_t parent = peek_ptr(w + kOffParent);
    const uint32_t count = peek(w + kOffCount);
    const uintptr_t children = peek_ptr(w + kOffChildren);
    if (!vtable)
        return;

    // Only record a class the first time it refills to something, and only when it has
    // children: an empty refill is the clear half of the pair.
    g_refills.fetch_add(1, std::memory_order_relaxed);
    if (count == 0 || !children)
        return;

    Seen s{};
    s.vtable = vtable;
    s.parent = rva_of(peek_ptr(parent));
    s.count = count;
    uint32_t texts = 0;
    for (uint32_t i = 0; i < 4 && i < count; ++i) {
        const uintptr_t child = peek_ptr(children + i * sizeof(uintptr_t));
        if (!child)
            continue;
        s.child_vt[i] = rva_of(peek_ptr(child));
        if (const uintptr_t t = find_text(child, 2)) {
            s.key1[i] = peek(t + kOffLabel);
            s.key2[i] = peek(t + kOffLabel2);
        }
        if (rva_of(peek_ptr(child)) == kTextVtable) {
            const uint32_t key = peek(child + kOffLabel);
            if (texts < 4)
                s.labels[texts] = key;
            ++texts;
        }
    }
    s.texts = texts;

    const uint32_t seq = g_refill_seq.fetch_add(1, std::memory_order_relaxed);
    g_ring[seq % kRing] = s;
    // Published only after the slot is written, so the fiber never reads a half record.
    g_ring_at.store(seq + 1, std::memory_order_release);
}

// --- Studio row (experiment) ------------------------------------------------------
//
// Photo mode's menu is a LIST (parent: a scroll box) of GRID rows. A toggle row is
// GRID{ bg, GRID{TEXT label, ...}, GRID{TEXT value}, BORDER } (live layout 2026-12-16).
// After the list refills (on the UI thread) one toggle row is cloned with the engine's
// own pipeline, its shared pointers cut, relabelled, and appended.
constexpr uint32_t kListVtable = 0x0631'AD00;
constexpr uint32_t kScrollVtable = 0x0631'1FE0;
constexpr uint32_t kGridVtable = 0x0631'00A0;
constexpr uint32_t kTextVariantA = 0x061A'0F90;
constexpr uint32_t kTextVariantB = 0x061A'7660;
constexpr uint32_t kRegistryRva = 0x0697'35F0;
constexpr uint32_t kDeepCloneRva = 0x019D'49E0;
constexpr uint32_t kInitWidgetRva = 0x0195'C2C0;
constexpr uint32_t kAssignIdRva = 0x0066'BD60;
constexpr uint32_t kInsertChildRva = 0x0199'8580;
constexpr uint32_t kTextRefreshRva = 0x00B8'51E0;
inline constexpr uint8_t kDeepCloneBytes[] = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x49, 0x8B,
                                              0x00, 0x4C, 0x89, 0xC6, 0x4C, 0x89, 0x4C, 0x24};
inline constexpr uint8_t kInitWidgetBytes[] = {0x56, 0x48, 0x83, 0xEC, 0x50, 0x48, 0x8D, 0x54,
                                               0x24, 0x30, 0x48, 0x8D, 0x44, 0x24, 0x2F, 0x4C};
inline constexpr uint8_t kAssignIdBytes[] = {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53,
                                             0x48, 0x83, 0xEC, 0x28, 0x8B, 0xA9, 0x34, 0x01};
inline constexpr uint8_t kInsertChildBytes[] = {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53,
                                                0x48, 0x83, 0xEC, 0x48, 0x44, 0x89, 0xC3, 0x44};
inline constexpr uint8_t kTextRefreshBytes[] = {0x56, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0xCE,
                                                0xE8, 0x43, 0x00, 0x00, 0x00, 0x48, 0x89, 0xF1};
// The last tab's own rows, by the label keys the menu gives them (read live). A list that
// shows one of these keys is that tab, so the row is adopted there and nowhere else.
inline constexpr uint32_t kEffectsKeys[] = {
    0x06DD'5511, // Gameplay Effects
    0x5177'48D8, // Filter
    0x4481'FD28, // Filter intensity
    0xB613'1194, // Vignette
    0x5B33'946B, // Colour isolation
    0xB3F6'3567, // Colour isolation intensity
};

// Text keys served by the screen mod's text table. This module serves both itself through
// the text lookup hook, so they keep resolving with or without the table.
//   0x50535001 "Studio Camera"   the row's label
//   0x50535002 "Game"/"Studio"   the row's value, live (a buffer this module rewrites)
constexpr uint32_t kRowLabelKey = 0x5053'5001;
constexpr uint32_t kRowValueKey = 0x5053'5002;
// The prompt bar's "Reset Camera" text key, served as "Autofocus".
constexpr uint32_t kResetCameraKey = 0xFD34'B43F;
constexpr char kResetCameraWords[] = "Autofocus";

using GetDescFn = void*(void* self);
using DeepCloneFn = uint8_t(void* src, void* desc, void** out, void* registry);
using InitWidgetFn = void(void* w);
using AssignIdFn = void(void* parent, void* child, uint32_t index);
using InsertChildFn = uint8_t(void* parent, void* child, int32_t index);
using TextRefreshFn = uint8_t(void* w);

// Off until the row is appended after the script's whole fill (appending after its first
// row put ours mid-list and crashed on tab switches).
constexpr bool kAppendRows = true;
// The camera-tab append (a row built after "Character") is retired: the row lives on the
// last tab now, on one of that tab's own rows.
constexpr bool kAppendCameraTab = false;
bool g_clone_ok = false;     // the pipeline's bytes matched at install
InsertChildFn* g_insert_orig = nullptr;
std::atomic<uint32_t> g_list_inserts{0};
std::atomic<int32_t> g_last_index{0};
std::atomic<uint32_t> g_rows_added{0};
std::atomic<uint32_t> g_rows_adopted{0};
std::atomic<uint32_t> g_last_fail{0};

uintptr_t child_at(uintptr_t w, uint32_t i) noexcept
{
    const uint32_t n = peek(w + kOffCount);
    const uintptr_t kids = peek_ptr(w + kOffChildren);
    return kids && i < n ? peek_ptr(kids + i * sizeof(uintptr_t)) : 0;
}

// A toggle row: 4 children, [1] a grid starting with a text, [2] a grid holding a text.
bool is_toggle_row(uintptr_t row) noexcept
{
    if (rva_of(peek_ptr(row)) != kGridVtable || peek(row + kOffCount) != 4)
        return false;
    const uintptr_t label = child_at(row, 1);
    const uintptr_t value = child_at(row, 2);
    return rva_of(peek_ptr(label)) == kGridVtable && rva_of(peek_ptr(value)) == kGridVtable &&
           rva_of(peek_ptr(child_at(label, 0))) == kTextVtable &&
           rva_of(peek_ptr(child_at(value, 0))) == kTextVtable;
}

// Cuts the pointers deep_clone leaves shared with the source (01 section 1.2), whole subtree.
void cut_shared(uintptr_t w, int depth) noexcept
{
    if (!w || depth > 8)
        return;
    const uint32_t vt = rva_of(peek_ptr(w));
    const uint64_t zero = 0;
    if (vt == kGridVtable) {
        core::guarded_store(w + 0x1C0, &zero, 4);
        core::guarded_store(w + 0x1C8, &zero, 8);
        core::guarded_store(w + 0x1D0, &zero, 4);
        core::guarded_store(w + 0x1D8, &zero, 8);
    } else if (vt == kTextVariantA || vt == kTextVariantB) {
        core::guarded_store(w + 0x168, &zero, 8);
        core::guarded_store(w + 0x170, &zero, 8);
        core::guarded_store(w + 0x178, &zero, 8);
        return;
    } else if (vt == kTextVtable) {
        core::guarded_store(w + 0x190, &zero, 8);
        core::guarded_store(w + 0x1B0, &zero, 8);
        return;
    }
    const uint32_t n = peek(w + kOffCount);
    for (uint32_t i = 0; i < n && i < 16; ++i)
        cut_shared(child_at(w, i), depth + 1);
}

bool has_our_row(uintptr_t list) noexcept
{
    const uint32_t n = peek(list + kOffCount);
    for (uint32_t i = 0; i < n && i < 64; ++i) {
        const uintptr_t row = child_at(list, i);
        if (is_toggle_row(row) && peek(child_at(child_at(row, 1), 0) + kOffLabel) == kRowLabelKey)
            return true;
    }
    return false;
}

[[maybe_unused]] void append_studio_row(uintptr_t list) noexcept
{
    if (!g_clone_ok || rva_of(peek_ptr(list)) != kListVtable ||
        rva_of(peek_ptr(peek_ptr(list + kOffParent))) != kScrollVtable)
        return;
    const uint32_t n = peek(list + kOffCount);
    if (n == 0 || n > 40 || has_our_row(list))
        return;
    uintptr_t src = 0;
    for (uint32_t i = 0; i < n && !src; ++i)
        if (is_toggle_row(child_at(list, i)))
            src = child_at(list, i);
    if (!src) {
        g_last_fail.store(1, std::memory_order_relaxed);
        return;
    }
    const core::Image& img = core::image();
    void* registry = reinterpret_cast<void*>(peek_ptr(img.at(kRegistryRva)));
    const uintptr_t vt = peek_ptr(src);
    auto* get_desc = reinterpret_cast<GetDescFn*>(peek_ptr(vt + 2 * sizeof(uintptr_t)));
    if (!registry || !get_desc) {
        g_last_fail.store(2, std::memory_order_relaxed);
        return;
    }
    void* desc = get_desc(reinterpret_cast<void*>(src));
    void* clone = nullptr;
    if (!desc || !reinterpret_cast<DeepCloneFn*>(img.at(kDeepCloneRva))(
                     reinterpret_cast<void*>(src), desc, &clone, registry) || !clone) {
        g_last_fail.store(3, std::memory_order_relaxed);
        return;
    }
    const auto row = reinterpret_cast<uintptr_t>(clone);
    cut_shared(row, 0);
    reinterpret_cast<InitWidgetFn*>(img.at(kInitWidgetRva))(clone);
    const uintptr_t label = child_at(child_at(row, 1), 0);
    const uintptr_t value = child_at(child_at(row, 2), 0);
    core::guarded_store(label + kOffLabel, &kRowLabelKey, 4);
    core::guarded_store(value + kOffLabel, &kRowValueKey, 4);
    auto* parent = reinterpret_cast<void*>(list);
    reinterpret_cast<AssignIdFn*>(img.at(kAssignIdRva))(parent, clone, n);
    auto* insert = g_insert_orig ? g_insert_orig
                                 : reinterpret_cast<InsertChildFn*>(img.at(kInsertChildRva));
    if (!insert(parent, clone, static_cast<int32_t>(n))) {
        g_last_fail.store(4, std::memory_order_relaxed);
        return;
    }
    auto* refresh = reinterpret_cast<TextRefreshFn*>(img.at(kTextRefreshRva));
    if (label)
        refresh(reinterpret_cast<void*>(label));
    if (value)
        refresh(reinterpret_cast<void*>(value));
    g_rows_added.fetch_add(1, std::memory_order_relaxed);
}

// Calls the original, records what it saw, then appends the Studio row to photo mode's
// menu list when this is that list.
// The walk in observe() is diagnostics only (DEBUG lines). It reads child pointers of every
// list-like widget the game refills, and on screens like the map many of those are stale:
// each bad read is an access violation the host logs with a full stack, 100-200 of them in
// a burst (2026-12-17 launcher log, 270 ms frames). Off unless mapping widgets again.
constexpr bool kObserveRefills = false;

void refill_detour(void* self)
{
    g_refill_orig(self);
    if (!kObserveRefills) {
        g_refills.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    __try {
        observe(self);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool is_photo_list(uintptr_t list) noexcept
{
    return rva_of(peek_ptr(list)) == kListVtable &&
           rva_of(peek_ptr(peek_ptr(list + kOffParent))) == kScrollVtable;
}

// --- Studio row via the list controller (05j, verified 2026-12-16) -------------------
//
// fill 0x100C800(controller, list, provider, first, count) returns once every row is in;
// each row is built by 0x1998390(controller, list, item, index). After a fill of photo
// mode's camera tab (last row "Character"), one more row is built the engine's own way from
// a copy of the last item, then relabelled. The next fill starts with the controller's
// clear, which handles that row like its own.
constexpr uint32_t kFillRva = 0x0100'C800;
constexpr uint32_t kBuildRowRva = 0x0199'8390;
constexpr uint32_t kSetLabelRva = 0x022D'D890;
inline constexpr uint8_t kFillBytes[] = {0x48, 0x81, 0xEC, 0xA8, 0x00, 0x00, 0x00, 0x44,
                                         0x8B, 0x94, 0x24, 0xD0, 0x00, 0x00, 0x00, 0x4C};
inline constexpr uint8_t kBuildRowBytes[] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x41,
                                             0x8A, 0x58, 0x28, 0x48, 0x89, 0xD7, 0x44, 0x89};
inline constexpr uint8_t kSetLabelBytes[] = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x39, 0x91,
                                             0x98, 0x01, 0x00, 0x00, 0x75, 0x07, 0x48, 0x83};
constexpr uint32_t kCharacterKey = 0x7B03'B39C; // last row of the camera tab
constexpr uint32_t kClearRva = 0x0100'C610;
constexpr uint32_t kRemoveRangeRva = 0x0148'F5A0;
constexpr uint32_t kCommandRva = 0x01B0'F490;
inline constexpr uint8_t kClearBytes[] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x50, 0x48,
                                          0x8D, 0x5C, 0x24, 0x28, 0x48, 0x89, 0xCF, 0x48};
inline constexpr uint8_t kRemoveRangeBytes[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56, 0x57,
                                                0x53, 0x48, 0x83, 0xEC, 0x28, 0x45, 0x85, 0xC9};
inline constexpr uint8_t kCommandBytes[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56, 0x57,
                                            0x55, 0x53, 0x48, 0x83, 0xEC, 0x40, 0x48, 0x8D};
using ClearFn = uintptr_t(void* controller, void* list);
using RemoveRangeFn = uintptr_t(void* controller, void* list, uint32_t start, uint32_t count);
using CommandFn = uintptr_t(void* controller, void* a2, void* a3, void* a4);
ClearFn* g_clear_orig = nullptr;
RemoveRangeFn* g_remove_orig = nullptr;
CommandFn* g_command_orig = nullptr;
// Where our row lives right now (written and read on the UI thread only).
void* g_our_controller = nullptr;
uintptr_t g_our_list = 0;
uintptr_t g_our_row = 0;
// Our row's two text widgets. The row stays bound to the item it was built from, so the
// binding keeps writing that item's keys; the setter hooks swap in ours for these two.
std::atomic<uintptr_t> g_our_label{0};
std::atomic<uintptr_t> g_our_value{0};
constexpr uint32_t kSetTwoRva = 0x022D'D900;
inline constexpr uint8_t kSetTwoBytes[] = {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53,
                                           0x48, 0x83, 0xEC, 0x28, 0x44, 0x8B, 0xB9, 0x98};
using SetTwoFn = void(void* text, uint32_t key1, uint32_t key2);
SetTwoFn* g_set_two_orig = nullptr;
void (*g_set_label_orig)(void*, uint32_t) = nullptr;

std::atomic<uint32_t> g_cmd_count[8]{};
std::atomic<uint32_t> g_label_hits{0};
std::atomic<uint32_t> g_label_seen_key{0};
std::atomic<uint32_t> g_removed{0};
std::atomic<uint32_t> g_fill_first{0};
std::atomic<uint32_t> g_fill_count{0};
std::atomic<uint32_t> g_item_key_off{0}; // offset + 1 of the label key in the item

// --- What the row is, where it sits, and how it is selected ---------------------------
//
// Written on the UI thread when the row is built and taken out again, read on the photo
// camera thread every frame.
std::atomic<uintptr_t> g_row_list{0};  // the list our row was appended to
std::atomic<uint32_t> g_row_index{0};  // our row's child index in it (the last one)
std::atomic<uint32_t> g_row_select{UINT32_MAX}; // +0x33C last seen on the list's group
std::atomic<uint32_t> g_row_on{0};              // frames our row held the selection
std::atomic<uint32_t> g_toggles{0};             // camera switches made from the row
std::atomic<uintptr_t> g_controller{0};
std::atomic<uintptr_t> g_pending_list{0};       // photo list filled, tab not yet known
std::atomic<uintptr_t> g_pending_controller{0};         // the list controller that last filled it
std::atomic<uintptr_t> g_provider{0};           // photo mode's row provider (the items)

// Photo mode's rows sit in a LIST; the list keeps no selected index (verified in memory:
// +0x1A8/+0x1AC do not follow the cursor). The row reports its own focus instead: unfocused
// it is a plain row, and while the menu has the cursor on it, it grows.
constexpr uint32_t kOffRowHeight = 0xA4; // f32, 131.0 unfocused / 208.0 focused
constexpr uint32_t kOffRowY = 0xAC;      // f32, the row's own y (slides by 77 px)
constexpr float kRowFocusGrowth = 20.0f; // px taller than idle = focused
std::atomic<float> g_row_idle_height{0.0f};
std::atomic<bool> g_row_focused{false};

// --- The row's strings ---------------------------------------------------------------
//
// A TEXT widget resolves the key in its +0x198 through 0x375D280 (verified: 0xB85CF0, the
// widget's resolver, calls it with the key). Serving our keys there means the row's label
// and value no longer depend on the screen mod's table being installed, and the value can
// be a buffer this module rewrites while photo mode is open.
constexpr uint32_t kTextLookupRva = 0x0375'D280;
inline constexpr uint8_t kTextLookupBytes[] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x40,
                                               0x45, 0x31, 0xC9, 0x31, 0xF6};
using LookupFn = const char*(void* ctx, uint32_t key, uint32_t flag);
LookupFn* g_lookup_orig = nullptr;

constexpr char kRowLabelWords[] = "Studio Camera";
constexpr size_t kValueCap = 16;
alignas(64) char g_value_words[kValueCap] = "Game";
// What the value widget currently shows; the camera state is the authority.
std::atomic<uint8_t> g_value_view{0}; // game::View shown in the row's value
std::atomic<uint32_t> g_value_refreshes{0};
std::atomic<uint32_t> g_value_faults{0};

// Rewrites the value text. Written from the camera thread, read by the UI thread when the
// text resolves: the tail goes in first and the first byte last, so a reader mid-update
// sees an empty string rather than a mix of the two.
void set_value_words(const char* words) noexcept
{
    char next[kValueCap] = {};
    for (size_t i = 0; i + 1 < kValueCap && words[i]; ++i)
        next[i] = words[i];
    if (std::memcmp(next, g_value_words, kValueCap) == 0)
        return;
    g_value_words[0] = '\0';
    std::atomic_thread_fence(std::memory_order_release);
    std::memcpy(g_value_words + 1, next + 1, kValueCap - 1);
    std::atomic_thread_fence(std::memory_order_release);
    g_value_words[0] = next[0];
}

// --- The settings rows below Studio Camera -------------------------------------------
//
// Built the same way, from the same item, right after it: each is a row whose switch is
// hidden and whose value text names the setting's state. Left/right on a focused row steps
// the setting.
enum class Extra : uint32_t { SaveAs, Exposure, ShotCamera, SuperRes, Follow, MotionBlur };
constexpr uint32_t kExtras = 6;
struct ExtraSpec {
    uint32_t label_key;
    uint32_t value_key;
    const char* label;
    const char* help; // photo mode's help line while the row is selected
};
constexpr ExtraSpec kExtraSpecs[kExtras] = {
    {0x5053'5011, 0x5053'5021, "Save as",
     "Choose the file type photos are saved as. RAW keeps the full light range for editing; RAW alone skips the PNG/JPG."},
    {0x5053'5012, 0x5053'5022, "Exposure",
     "Shutter time. Fast (1/8000 s) freezes motion; slow lets moving things blur along their path."},
    {0x5053'5013, 0x5053'5023, "Shot Camera",
     "Lock the camera's current spot as the shot. Photos are then taken from there."},
    {0x5053'5014, 0x5053'5024, "Super Resolution",
     "Take a photo larger than the screen from one view. Larger sizes take longer."},
    {0x5053'5015, 0x5053'5025, "Follow Player",
     "During a long exposure the camera rides with you or your car: you stay sharp, the world blurs."},
    {0x5053'5016, 0x5053'5026, "Motion Blur in Shots",
     "The game's own motion blur in single photos. Long exposures turn it off while they average."},
};
constexpr const char* kRowHelpWords =
    "Choose the view: the game's camera, the free Studio camera, or the locked shot.";
// Photo mode's help line is a text widget holding a literal string the game sets when one of
// its own rows is selected; our rows set nothing, so the last line stayed. While a Studio
// row is selected the widget is given this key instead, and it resolves to that row's line.
constexpr uint32_t kHelpKey = 0x5053'5030;
std::atomic<uint32_t> g_help_focus{UINT32_MAX}; // the Studio row whose line is shown
alignas(64) char g_x_words[kExtras][kValueCap] = {"PNG", "Off", "Not set", "Off", "Off", "Game"};
std::atomic<uintptr_t> g_x_row[kExtras]{};
std::atomic<uintptr_t> g_x_label[kExtras]{};
std::atomic<uintptr_t> g_x_value[kExtras]{};
std::atomic<uintptr_t> g_x_part[kExtras][4]{};
std::atomic<uint32_t> g_x_index[kExtras]{};
std::atomic<uint32_t> g_x_built{0};
std::atomic<uint32_t> g_x_focused{UINT32_MAX};
std::atomic<uint32_t> g_x_steps{0};

void set_words(char* dst, const char* words) noexcept
{
    char next[kValueCap] = {};
    for (size_t i = 0; i + 1 < kValueCap && words[i]; ++i)
        next[i] = words[i];
    if (std::memcmp(next, dst, kValueCap) == 0)
        return;
    dst[0] = '\0';
    std::atomic_thread_fence(std::memory_order_release);
    std::memcpy(dst + 1, next + 1, kValueCap - 1);
    std::atomic_thread_fence(std::memory_order_release);
    dst[0] = next[0];
}

// Which extra (and which of its texts) a key or a text widget belongs to.
int extra_of_key(uint32_t key, bool& value) noexcept
{
    for (uint32_t i = 0; i < kExtras; ++i) {
        if (key == kExtraSpecs[i].label_key || key == kExtraSpecs[i].value_key) {
            value = key == kExtraSpecs[i].value_key;
            return static_cast<int>(i);
        }
    }
    return -1;
}

uint32_t extra_key_of_text(uintptr_t t) noexcept
{
    if (!t)
        return 0;
    for (uint32_t i = 0; i < kExtras; ++i) {
        if (t == g_x_label[i].load(std::memory_order_relaxed))
            return kExtraSpecs[i].label_key;
        if (t == g_x_value[i].load(std::memory_order_relaxed))
            return kExtraSpecs[i].value_key;
    }
    return 0;
}

const char* lookup_detour(void* ctx, uint32_t key, uint32_t flag)
{
    if (key == kRowLabelKey)
        return kRowLabelWords;
    if (key == kRowValueKey)
        return g_value_words;
    // Photo mode's "Reset Camera" prompt: L3 autofocuses instead (game/camera.cpp).
    if (key == kResetCameraKey)
        return kResetCameraWords;
    {
        bool value = false;
        const int x = extra_of_key(key, value);
        if (x >= 0)
            return value ? g_x_words[x] : kExtraSpecs[x].label;
    }
    if (key == kHelpKey) {
        const uint32_t shown = g_help_focus.load(std::memory_order_relaxed);
        return shown == 100u ? kRowHelpWords
                             : (shown < kExtras ? kExtraSpecs[shown].help : "");
    }
    return g_lookup_orig ? g_lookup_orig(ctx, key, flag) : nullptr;
}

uint32_t our_key(void* text, uint32_t key) noexcept
{
    const auto t = reinterpret_cast<uintptr_t>(text);
    if (t && (t == g_our_label.load(std::memory_order_relaxed) ||
              t == g_our_value.load(std::memory_order_relaxed))) {
        g_label_hits.fetch_add(1, std::memory_order_relaxed);
        g_label_seen_key.store(key, std::memory_order_relaxed);
    }
    if (t && t == g_our_label.load(std::memory_order_relaxed))
        return kRowLabelKey;
    if (t && t == g_our_value.load(std::memory_order_relaxed))
        return kRowValueKey;
    if (const uint32_t x = extra_key_of_text(t))
        return x;
    return key;
}

void set_label_detour(void* text, uint32_t key)
{
    g_set_label_orig(text, our_key(text, key));
}

void set_two_detour(void* text, uint32_t key1, uint32_t key2)
{
    g_set_two_orig(text, our_key(text, key1), key2);
}

using FillFn = uintptr_t(void* controller, void* list, void* provider, uint32_t first,
                         uint32_t count);
using BuildRowFn = uintptr_t(void* controller, void* list, void* item, uint32_t index);
using SetLabelFn = void(void* text, uint32_t key);
FillFn* g_fill_orig = nullptr;
BuildRowFn* g_build_orig = nullptr;



std::atomic<uint32_t> g_fault_code{0};
std::atomic<uint32_t> g_fault_rva{0};
std::atomic<uint32_t> g_fault_stage{0};
std::atomic<uint32_t> g_stage{0};

int note_fault(EXCEPTION_POINTERS* ep) noexcept
{
    g_fault_code.store(ep->ExceptionRecord->ExceptionCode, std::memory_order_relaxed);
    g_fault_rva.store(rva_of(reinterpret_cast<uintptr_t>(ep->ExceptionRecord->ExceptionAddress)),
                      std::memory_order_relaxed);
    g_fault_stage.store(g_stage.load(std::memory_order_relaxed), std::memory_order_relaxed);
    return EXCEPTION_EXECUTE_HANDLER;
}

thread_local bool t_building = false;

// The range the fill in progress on this thread was asked for (the item handed to the row
// builder only lives during the fill, so our row is built right after the last one).
thread_local uintptr_t t_fill_list = 0;
thread_local uint32_t t_fill_last = 0;
thread_local uint32_t t_fill_first = 0;
thread_local uint32_t t_fill_count = 0;
// The fill's first item. The builder is handed one reused buffer, so the item is copied
// (+0x18 binding, +0x20 row type, +0x28 flag); what it points at lives for the whole fill.
thread_local void* t_first_item = nullptr;
alignas(16) thread_local uint8_t t_first_copy[0x40]{};
// The last tab (Overlays) is the one fill of exactly this many items.
constexpr uint32_t kLastTabCount = 6;
constexpr bool kAppendLastTab = true;
void append_last_tab(void* controller, uintptr_t list, void* item) noexcept;
void add_studio_row(void* controller, uintptr_t list, void* item) noexcept;

constexpr uint32_t kPhotoScriptHash = 0xE1B6'886F;

uintptr_t build_detour(void* controller, void* list, void* item, uint32_t index)
{
    const uintptr_t r = g_build_orig(controller, list, item, index);
    if (!t_building && t_fill_list && reinterpret_cast<uintptr_t>(list) == t_fill_list &&
        index == t_fill_first)
        t_first_item = core::guarded_copy(t_first_copy, reinterpret_cast<uintptr_t>(item),
                                          sizeof t_first_copy)
                           ? t_first_copy
                           : nullptr;
    if (!t_building && t_fill_list && reinterpret_cast<uintptr_t>(list) == t_fill_list &&
        index == t_fill_last) {
        __try {
            if (kAppendCameraTab)
                add_studio_row(controller, t_fill_list, item);
            // On the last tab, one more row below the factory rows, built from the tab's
            // first item (Gameplay Effects, a toggle that is always shown).
            if (kAppendLastTab && t_fill_first == 0 && t_fill_count == kLastTabCount &&
                t_first_item)
                append_last_tab(controller, t_fill_list, t_first_item);
        } __except (note_fault(GetExceptionInformation())) {
            t_building = false;
            g_last_fail.store(9, std::memory_order_relaxed);
        }
    }
    return r;
}

uintptr_t label_text(uintptr_t row) noexcept
{
    return is_toggle_row(row) ? child_at(child_at(row, 1), 0) : 0;
}

// The row's label text whatever shape the row is: a toggle row keeps it at [1][0], any other
// row somewhere under its label grid.
uintptr_t row_label(uintptr_t row) noexcept
{
    if (!row)
        return 0;
    if (const uintptr_t t = label_text(row))
        return t;
    const uintptr_t grid = child_at(row, 1);
    return grid ? find_text(grid, 2) : 0;
}

void add_studio_row(void* controller, uintptr_t list, void* item) noexcept
{
    const uint32_t n = peek(list + kOffCount);
    if (n == 0 || n > 40 || !item)
        return;
    const uintptr_t last = child_at(list, n - 1);
    // Camera tab: ten rows ending in a toggle. On the first open the label keys arrive after
    // the build, so the key cannot identify the tab yet.
    const uint32_t last_key = peek(label_text(last) + kOffLabel);
    if (!is_toggle_row(last) || (last_key ? last_key != kCharacterKey : n != 10)) {
        g_last_fail.store(10, std::memory_order_relaxed);
        return;
    }
    // Where the item keeps its label key, for the log.
    const auto it = reinterpret_cast<uintptr_t>(item);
    for (uint32_t off = 0; off < 0x100; off += 4)
        if (peek(it + off) == kCharacterKey) {
            g_item_key_off.store(off + 1, std::memory_order_relaxed);
            break;
        }
    // What a row of our own would have to be: the item's description id (+0x20), the
    // binding object applied to the row (+0x18) and its flag byte (+0x28).
    {
        static uintptr_t said_item = 0;
        if (it != said_item) {
            said_item = it;
            char hex[3 * 20 + 1] = "";
            int at = 0;
            for (uint32_t i = 0; i < 20; ++i) {
                const auto b = core::read<uint8_t>(it + i);
                at += std::snprintf(hex + at, sizeof hex - static_cast<size_t>(at), "%02X",
                                    b ? *b : 0);
            }
            PSP_INFO("studio menu: row item 0x%llX desc +20 %08X, binding +18 0x%llX, +28 %02X, "
                     "head %s",
                     static_cast<unsigned long long>(it), peek(it + 0x20),
                     static_cast<unsigned long long>(peek_ptr(it + 0x18)),
                     core::read<uint8_t>(it + 0x28) ? *core::read<uint8_t>(it + 0x28) : 0, hex);
        }
    }
    g_stage.store(1, std::memory_order_relaxed);
    t_building = true;
    g_build_orig(controller, reinterpret_cast<void*>(list), item, n);
    t_building = false;
    if (peek(list + kOffCount) != n + 1) {
        g_last_fail.store(11, std::memory_order_relaxed);
        return;
    }
    const uintptr_t row = child_at(list, n);
    g_our_controller = controller;
    g_our_list = list;
    g_our_row = row;
    const uintptr_t text = label_text(row);
    if (!text) {
        g_last_fail.store(12, std::memory_order_relaxed);
        return;
    }
    g_stage.store(2, std::memory_order_relaxed);
    const uintptr_t value = child_at(child_at(row, 2), 0);
    g_our_label.store(text, std::memory_order_relaxed);
    g_our_value.store(value, std::memory_order_relaxed);
    auto* set_label = g_set_label_orig
                          ? g_set_label_orig
                          : reinterpret_cast<SetLabelFn*>(core::image().at(kSetLabelRva));
    set_label(reinterpret_cast<void*>(text), kRowLabelKey);
    if (value)
        set_label(reinterpret_cast<void*>(value), kRowValueKey);
    // Hand the row to the camera thread: from here on it can be selected and switched.
    g_row_list.store(list, std::memory_order_relaxed);
    g_row_index.store(n, std::memory_order_relaxed);
    g_row_select.store(UINT32_MAX, std::memory_order_relaxed);
    g_rows_added.fetch_add(1, std::memory_order_relaxed);
}

[[maybe_unused]] uint32_t tab_key_in(uintptr_t list) noexcept
{
    const uint32_t n = peek(list + kOffCount);
    for (uint32_t i = 0; i < n && i < 20; ++i) {
        const uintptr_t text = row_label(child_at(list, i));
        const uint32_t key = text ? peek(text + kOffLabel) : 0;
        if (!key)
            continue;
        for (const uint32_t known : kEffectsKeys)
            if (known == key)
                return key;
    }
    return 0;
}

// Rows the menu hides (the last tab's intensity rows hide while their option is off) keep a
// "visible" bool at +0x153, stored by the binding through a bool store-if-changed helper
// (write watch 2026-12-16: 0x1420540(?, ?, flag, bool* field), write site 0x1420557;
// returns 1 unchanged / 2 changed). For our row the field stays true.
constexpr uint32_t kBoolStoreRva = 0x0142'0540;
constexpr uint32_t kOffRowVisible = 0x153;
inline constexpr uint8_t kBoolStoreBytes[] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x41,
                                              0x8A, 0x19, 0x4C, 0x89, 0xCE, 0x45, 0x84, 0xC0};
using BoolStoreFn = uint32_t(void* a1, void* a2, uint8_t a3, uint8_t* field);
BoolStoreFn* g_bool_store_orig = nullptr;
std::atomic<uintptr_t> g_host_row{0};
std::atomic<uint32_t> g_kept_visible{0};

// The toggle's switch is four images under row[1][1][0][0]; which pair is shown is the
// switch state (2026-12-16, flipping the bound option): parts 0 and 2 shown = off,
// parts 1 and 3 shown = on. Each part's +0x154 is its bound "shown" bool, +0x155 the
// effective one, and +0x148 its dirty flags (the game ORs 0xD00 in when it changes).
constexpr uint32_t kSwitchParts = 4;
std::atomic<uintptr_t> g_switch_part[kSwitchParts]{};
std::atomic<uint32_t> g_switch_on{0};
std::atomic<uint32_t> g_switch_sets{0};

bool switch_part_shown(uint32_t k) noexcept
{
    const bool on = g_switch_on.load(std::memory_order_relaxed) != 0;
    return (k == 1 || k == 3) ? on : !on;
}

uint32_t bool_store_detour(void* a1, void* a2, uint8_t a3, uint8_t* field)
{
    const auto addr = reinterpret_cast<uintptr_t>(field);
    for (uint32_t k = 0; k < kSwitchParts; ++k) {
        const uintptr_t part = g_switch_part[k].load(std::memory_order_relaxed);
        if (part && addr == part + kOffRowVisible + 1) {
            const uint8_t before = *field;
            g_bool_store_orig(a1, a2, a3, field);
            *field = switch_part_shown(k) ? 1 : 0;
            return before == *field ? 1u : 2u;
        }
    }
    for (uint32_t i = 0; i < kExtras; ++i) {
        const uintptr_t xr = g_x_row[i].load(std::memory_order_relaxed);
        if (!xr)
            continue;
        uint8_t keep = 2;
        if (addr == xr + kOffRowVisible || addr == xr + kOffRowVisible + 1)
            keep = 1;
        for (uint32_t k = 0; k < 4 && keep == 2; ++k) {
            const uintptr_t part = g_x_part[i][k].load(std::memory_order_relaxed);
            if (part && addr == part + kOffRowVisible + 1)
                keep = 0;
        }
        if (keep != 2) {
            const uint8_t before = *field;
            g_bool_store_orig(a1, a2, a3, field);
            *field = keep;
            return before == keep ? 1u : 2u;
        }
    }
    const uintptr_t row = g_host_row.load(std::memory_order_relaxed);
    const auto at = reinterpret_cast<uintptr_t>(field);
    // +0x153 and +0x154 are both bound bools; +0x154 is the one the last tab's intensity
    // rows hide by (write watch 2026-12-16, same helper), +0x155 follows from them.
    if (!row || (at != row + kOffRowVisible && at != row + kOffRowVisible + 1))
        return g_bool_store_orig(a1, a2, a3, field);
    const uint8_t before = *field;
    g_bool_store_orig(a1, a2, a3, field);
    *field = 1;
    g_kept_visible.fetch_add(1, std::memory_order_relaxed);
    return before == 1 ? 1u : 2u;
}

// The last row of the last tab becomes this module's row. Nothing is added to the list and
// nothing is taken away: the row keeps its item, its binding and its row type, and only its
// two text keys change, so the menu rebuilds it like any other row on every fill.
//
// Its value text is not always where a toggle keeps it: a toggle row's value is [2][0], a
// slider's is the second text in the label grid (its readout is a literal, not a key).
void adopt_row(void* controller, uintptr_t list) noexcept
{
    (void)controller;
    const uint32_t n = peek(list + kOffCount);
    if (n < 2)
        return;
    const uintptr_t row = child_at(list, n - 1);
    const uintptr_t text = row_label(row);
    if (!text) {
        g_last_fail.store(16, std::memory_order_relaxed);
        return;
    }
    // A text the row writes its value into: the toggle's own grid first, then the slider's
    // readout in the label grid.
    uintptr_t value = child_at(child_at(row, 2), 0);
    if (!value || (rva_of(peek_ptr(value)) != kTextVtable &&
                   rva_of(peek_ptr(value)) != kTextVariantA &&
                   rva_of(peek_ptr(value)) != kTextVariantB)) {
        const uintptr_t label_grid = child_at(row, 1);
        value = label_grid && peek(label_grid + kOffCount) > 1 ? child_at(label_grid, 1) : 0;
    }
    g_our_label.store(text, std::memory_order_relaxed);
    g_our_value.store(value, std::memory_order_relaxed);
    g_host_row.store(row, std::memory_order_relaxed);
    {
        // Shown from the start: the binding stored "hidden" while the row was built.
        const uint8_t on[3] = {1, 1, 1}; // +0x153, +0x154, +0x155 (effective)
        core::guarded_store(row + kOffRowVisible, on, sizeof on);
    }
    {
        const uintptr_t sw = child_at(child_at(child_at(child_at(row, 1), 1), 0), 0);
        const bool fits = sw && peek(sw + kOffCount) >= kSwitchParts;
        for (uint32_t k = 0; k < kSwitchParts; ++k)
            g_switch_part[k].store(fits ? child_at(sw, k) : 0, std::memory_order_relaxed);
    }
    g_row_list.store(list, std::memory_order_relaxed);
    g_row_index.store(n - 1, std::memory_order_relaxed);
    g_row_select.store(UINT32_MAX, std::memory_order_relaxed);
    g_row_idle_height.store(core::read<float>(row + kOffRowHeight).value_or(0.0f),
                            std::memory_order_relaxed);
    auto* set_label = g_set_label_orig
                          ? g_set_label_orig
                          : reinterpret_cast<SetLabelFn*>(core::image().at(kSetLabelRva));
    set_label(reinterpret_cast<void*>(text), kRowLabelKey);
    if (value)
        set_label(reinterpret_cast<void*>(value), kRowValueKey);
    PSP_INFO("studio row: last row %u of %u is ours (label 0x%llX, value 0x%llX, idle %.0f)",
             n - 1, n, static_cast<unsigned long long>(text),
             static_cast<unsigned long long>(value),
             g_row_idle_height.load(std::memory_order_relaxed));
    g_rows_adopted.fetch_add(1, std::memory_order_relaxed);
}

// Forgets the row (without touching the list): used when the engine's own clear or fill is
// about to rebuild every child, including the one this module looks after.
void forget_row() noexcept
{
    g_row_list.store(0, std::memory_order_relaxed);
    g_row_index.store(0, std::memory_order_relaxed);
    g_row_select.store(UINT32_MAX, std::memory_order_relaxed);
    g_our_label.store(0, std::memory_order_relaxed);
    g_our_value.store(0, std::memory_order_relaxed);
    g_host_row.store(0, std::memory_order_relaxed);
    for (auto& part : g_switch_part)
        part.store(0, std::memory_order_relaxed);
    for (uint32_t i = 0; i < kExtras; ++i) {
        g_x_row[i].store(0, std::memory_order_relaxed);
        g_x_label[i].store(0, std::memory_order_relaxed);
        g_x_value[i].store(0, std::memory_order_relaxed);
        for (auto& part : g_x_part[i])
            part.store(0, std::memory_order_relaxed);
    }
    g_x_focused.store(UINT32_MAX, std::memory_order_relaxed);
}

// Builds one row below the last tab's factory rows from a live item of this fill, then
// makes it this module's row (labels, visibility, focus). The next update of the list takes
// it out again first (take_our_row_out), so the controller's counts match the script's.
void append_last_tab(void* controller, uintptr_t list, void* item) noexcept
{
    const uint32_t n = peek(list + kOffCount);
    if (n == 0 || n > 40)
        return;
    t_building = true;
    g_build_orig(controller, reinterpret_cast<void*>(list), item, n);
    t_building = false;
    if (peek(list + kOffCount) != n + 1) {
        g_last_fail.store(11, std::memory_order_relaxed);
        return;
    }
    g_our_controller = controller;
    g_our_list = list;
    g_our_row = child_at(list, n);
    adopt_row(controller, list);
    // The settings rows, one after another under it, from the same item.
    uint32_t built = 0;
    auto* set_label = g_set_label_orig
                          ? g_set_label_orig
                          : reinterpret_cast<SetLabelFn*>(core::image().at(kSetLabelRva));
    for (uint32_t i = 0; i < kExtras; ++i) {
        const uint32_t at = n + 1 + i;
        t_building = true;
        g_build_orig(controller, reinterpret_cast<void*>(list), item, at);
        t_building = false;
        if (peek(list + kOffCount) != at + 1) {
            g_last_fail.store(17, std::memory_order_relaxed);
            break;
        }
        const uintptr_t row = child_at(list, at);
        const uintptr_t text = row_label(row);
        const uintptr_t value = child_at(child_at(row, 2), 0);
        g_x_row[i].store(row, std::memory_order_relaxed);
        g_x_label[i].store(text, std::memory_order_relaxed);
        g_x_value[i].store(value, std::memory_order_relaxed);
        g_x_index[i].store(at, std::memory_order_relaxed);
        const uint8_t on[3] = {1, 1, 1};
        core::guarded_store(row + kOffRowVisible, on, sizeof on);
        if (text)
            set_label(reinterpret_cast<void*>(text), kExtraSpecs[i].label_key);
        if (value)
            set_label(reinterpret_cast<void*>(value), kExtraSpecs[i].value_key);
        ++built;
    }
    g_x_built.store(built, std::memory_order_relaxed);
    PSP_INFO("studio row: built below the last tab's %u rows (+%u settings rows)", n, built);
}

// Takes our row out of the list before the controller does anything else to it, so every
// count the controller reads (its own +0x16C arithmetic included) matches the script's.
// (Only for a row this module inserted itself; a row the engine built from our item is
// cleared by the engine like any other.)
void take_our_row_out(void* controller) noexcept
{
    if (!g_our_row || controller != g_our_controller)
        return;
    // Stop the camera thread acting on a row that is about to go.
    forget_row();
    const uint32_t ours = 1 + g_x_built.exchange(0, std::memory_order_relaxed);
    __try {
        const uint32_t n = peek(g_our_list + kOffCount);
        if (n >= ours && child_at(g_our_list, n - ours) == g_our_row) {
            g_removed.fetch_add(ours, std::memory_order_relaxed);
            g_remove_orig(controller, reinterpret_cast<void*>(g_our_list), n - ours, ours);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_last_fail.store(13, std::memory_order_relaxed);
    }
    g_our_row = 0;
    g_our_list = 0;
    g_our_controller = nullptr;
}

uintptr_t clear_detour(void* controller, void* list)
{
    take_our_row_out(controller);
    forget_row();
    return g_clear_orig(controller, list);
}

uintptr_t remove_detour(void* controller, void* list, uint32_t start, uint32_t count)
{
    take_our_row_out(controller);
    forget_row();
    return g_remove_orig(controller, list, start, count);
}

uintptr_t command_detour(void* controller, void* a2, void* a3, void* a4)
{
    if (controller == g_our_controller) {
        const uint32_t cmd = peek(reinterpret_cast<uintptr_t>(a4) + 8) - 1;
        g_cmd_count[cmd < 7 ? cmd : 7].fetch_add(1, std::memory_order_relaxed);
    }
    take_our_row_out(controller);
    forget_row();
    return g_command_orig(controller, a2, a3, a4);
}

uintptr_t fill_detour(void* controller, void* list, void* provider, uint32_t first,
                      uint32_t count)
{
    take_our_row_out(controller);
    forget_row();
    const auto l = reinterpret_cast<uintptr_t>(list);
    bool ours = false;
    __try {
        ours = kAppendRows && count && is_photo_list(l);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    if (ours) {
        g_fill_first.store(first, std::memory_order_relaxed);
        g_fill_count.store(count, std::memory_order_relaxed);
        g_list_inserts.fetch_add(1, std::memory_order_relaxed);
        g_last_index.store(static_cast<int32_t>(first + count), std::memory_order_relaxed);
        g_controller.store(reinterpret_cast<uintptr_t>(controller), std::memory_order_relaxed);
        // Every fill of photo mode's list, with the object it asks for items: the row only
        // exists while these agree on one more item than the script has.
        PSP_DEBUG("studio menu: fill list 0x%llX provider 0x%llX first %u count %u",
                 static_cast<unsigned long long>(l),
                 static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(provider)), first,
                 count);
        g_provider.store(reinterpret_cast<uintptr_t>(provider), std::memory_order_relaxed);
    }
    const uintptr_t saved_list = t_fill_list;
    const uint32_t saved_last = t_fill_last;
    t_fill_list = ours ? l : 0;
    t_fill_last = first + count - 1;
    const uint32_t saved_first = t_fill_first, saved_count = t_fill_count;
    void* const saved_item = t_first_item;
    t_fill_first = first;
    t_fill_count = count;
    t_first_item = nullptr;
    g_stage.store(0, std::memory_order_relaxed);
    const uintptr_t r = g_fill_orig(controller, list, provider, first, count);
    t_fill_list = saved_list;
    t_fill_last = saved_last;
    t_fill_first = saved_first;
    t_fill_count = saved_count;
    t_first_item = saved_item;
    // The last tab's own rows say so; on that tab the last row becomes this module's row.
    // Which tab this is shows only once the rows' bindings store their label keys (right
    // after the fill the rows still carry the keys of whatever tab used them before), so the
    // row is adopted from the key store, when one of the last tab's own keys arrives.
    if (ours) {
        g_pending_list.store(l, std::memory_order_relaxed);
        g_pending_controller.store(reinterpret_cast<uintptr_t>(controller),
                                   std::memory_order_relaxed);
    }
    return r;
}

// --- Per frame on the photo camera thread ---------------------------------------------
//
// Everything below runs inside the camera update: the only code of ours that runs while
// photo mode holds the world. It reads which row is selected, acts on left/right while it
// is ours, and keeps the row's value text and (below) the bottom bar's texts in step.

// Keeps the row's value on the camera's real state, whoever changed it: the row's own
// left/right, the L3+R3 tap, or photo mode closing and opening.
// Shows the switch for the Studio camera's state: the right pair of images, written the way
// the game writes them (bound bool, effective bool, dirty flags).
// Widget show / hide (0x66A2E0 / 0x10DA500, rcx = widget): set the effective "shown" bool
// at +0x155 and tell the parent to lay out again, the way the game itself does it. Only the
// widget's own state changes; nothing is written by hand.
constexpr uint32_t kShowRva = 0x0066'A2E0, kHideRva = 0x010D'A500;
inline constexpr uint8_t kShowBytes[] = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0xBA, 0x01, 0x00,
                                         0x00, 0x00, 0x48, 0x89, 0xCE, 0xC6, 0x81, 0x55, 0x01,
                                         0x00, 0x00, 0x01};
inline constexpr uint8_t kHideBytes[] = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0xBA, 0x01, 0x00,
                                         0x00, 0x00, 0x48, 0x89, 0xCE, 0xC6, 0x81, 0x55, 0x01,
                                         0x00, 0x00, 0x00};
using ShowFn = void(void* widget);
std::atomic<int> g_show_ok{-1}; // -1 unchecked, 0 mismatch, 1 ok

bool show_hide_ok() noexcept
{
    int ok = g_show_ok.load(std::memory_order_relaxed);
    if (ok < 0) {
        ok = core::image_matches(kShowRva, kShowBytes) && core::image_matches(kHideRva, kHideBytes)
                 ? 1
                 : 0;
        g_show_ok.store(ok, std::memory_order_relaxed);
        if (!ok)
            PSP_WARN("studio row: widget show/hide does not match this build; switch not drawn");
    }
    return ok != 0;
}

// Shows a row's switch parts: mode 0 = off, 1 = on, 2 = no switch (all hidden). The parts are
// looked up from the row on screen every time (the cache only answers the bool store), and
// only while the row is still photo mode's, at the index it was built at.
void sync_parts(uintptr_t row, uint32_t index, int mode, std::atomic<uintptr_t>* cache) noexcept
{
    const uintptr_t list = g_row_list.load(std::memory_order_relaxed);
    if (!list || !row || !is_photo_list(list))
        return;
    if (index >= peek(list + kOffCount) || child_at(list, index) != row)
        return;
    if (!show_hide_ok())
        return;
    const uintptr_t sw = child_at(child_at(child_at(child_at(row, 1), 1), 0), 0);
    if (!sw || peek(sw + kOffCount) < kSwitchParts)
        return;
    const core::Image& img = core::image();
    for (uint32_t k = 0; k < kSwitchParts; ++k) {
        const uintptr_t part = child_at(sw, k);
        cache[k].store(part, std::memory_order_relaxed);
        if (!part || peek_ptr(part + kOffParent) != sw)
            return;
        const uint8_t want =
            mode == 2 ? 0 : ((k == 1 || k == 3) ? (mode == 1 ? 1 : 0) : (mode == 1 ? 0 : 1));
        uint8_t now[2] = {};
        if (!core::guarded_copy(now, part + kOffRowVisible + 1, sizeof now))
            return;
        if (now[0] == want && now[1] == want)
            continue;
        __try {
            *reinterpret_cast<volatile uint8_t*>(part + kOffRowVisible + 1) = want;
            if (now[1] != want)
                reinterpret_cast<ShowFn*>(img.at(want ? kShowRva : kHideRva))(
                    reinterpret_cast<void*>(part));
        } __except (note_fault(GetExceptionInformation())) {
            g_last_fail.store(15, std::memory_order_relaxed);
            return;
        }
        g_switch_sets.fetch_add(1, std::memory_order_relaxed);
    }
}

void sync_switch(bool on) noexcept
{
    g_switch_on.store(on ? 1 : 0, std::memory_order_relaxed);
    sync_parts(g_host_row.load(std::memory_order_relaxed),
               g_row_index.load(std::memory_order_relaxed), on ? 1 : 0, g_switch_part);
    for (uint32_t i = 0; i < kExtras; ++i)
        sync_parts(g_x_row[i].load(std::memory_order_relaxed),
                   g_x_index[i].load(std::memory_order_relaxed), 2, g_x_part[i]);
}

// The settings rows' value words, from the settings themselves.
void extra_words(uint32_t i, char* out) noexcept
{
    switch (static_cast<Extra>(i)) {
    case Extra::SaveAs:
        std::snprintf(out, kValueCap, "%s", capture::grab_format_name(capture::grab_format()));
        break;
    case Extra::Exposure:
        capture::grab_exposure_words(capture::grab_exposure_us(), out, kValueCap);
        break;
    case Extra::ShotCamera:
        std::snprintf(out, kValueCap, "%s", game::camera_shot_locked() ? "Locked" : "Not set");
        break;
    case Extra::Follow:
        std::snprintf(out, kValueCap, "%s", capture::grab_follow() ? "On" : "Off");
        break;
    case Extra::MotionBlur: {
        const int pct = game::camera_motion_blur();
        if (pct < 0)
            std::snprintf(out, kValueCap, "Game");
        else if (pct == 0)
            std::snprintf(out, kValueCap, "Off");
        else
            std::snprintf(out, kValueCap, "%d%%", pct);
        break;
    }
    case Extra::SuperRes: {
        const uint32_t f = capture::grab_super();
        if (f <= 1)
            std::snprintf(out, kValueCap, "Off");
        else
            std::snprintf(out, kValueCap, "%ux", f);
        break;
    }
    }
}

void sync_extras() noexcept
{
    for (uint32_t i = 0; i < kExtras; ++i) {
        char words[kValueCap] = {};
        extra_words(i, words);
        if (std::memcmp(words, g_x_words[i], kValueCap) == 0)
            continue;
        set_words(g_x_words[i], words);
        auto* w = reinterpret_cast<void*>(g_x_value[i].load(std::memory_order_relaxed));
        if (w && !game::text_widget_reload(w))
            g_value_faults.fetch_add(1, std::memory_order_relaxed);
    }
}

// Left/right on a settings row: one step of its setting.
void step_extra(uint32_t i, int dir, uintptr_t cam_obj) noexcept
{
    switch (static_cast<Extra>(i)) {
    case Extra::SaveAs: {
        const int n = static_cast<int>(capture::kFormatCount);
        const int at = static_cast<int>(capture::grab_format());
        const auto next = static_cast<capture::OutputFormat>((at + dir + n) % n);
        capture::grab_set_format(next);
        PSP_INFO("studio row: save as %s", capture::grab_format_name(next));
        break;
    }
    case Extra::Exposure: {
        const uint32_t next = capture::grab_exposure_step(capture::grab_exposure_us(), dir);
        capture::grab_set_exposure_us(next);
        PSP_INFO("studio row: exposure %u us", next);
        break;
    }
    case Extra::ShotCamera:
        if (game::camera_shot_locked())
            game::camera_shot_reset();
        else
            (void)game::camera_shot_lock_here(cam_obj);
        break;
    case Extra::Follow:
        capture::grab_set_follow(!capture::grab_follow());
        PSP_INFO("studio row: follow player %s", capture::grab_follow() ? "on" : "off");
        break;
    case Extra::MotionBlur: {
        constexpr int kSteps[] = {-1, 0, 25, 50, 75, 100};
        constexpr int n = static_cast<int>(std::size(kSteps));
        const int cur = game::camera_motion_blur();
        int at = 0;
        for (int k = 0; k < n; ++k)
            if (kSteps[k] == cur)
                at = k;
        const int next = kSteps[(at + dir + n) % n];
        game::camera_set_motion_blur(next);
        PSP_INFO("studio row: motion blur %d", next);
        break;
    }
    case Extra::SuperRes: {
        const int f = static_cast<int>(capture::grab_super()); // 1..4
        const int next = ((f - 1 + dir) % 4 + 4) % 4 + 1;
        capture::grab_set_super(static_cast<uint32_t>(next));
        PSP_INFO("studio row: super resolution %dx", next);
        break;
    }
    }
    g_x_steps.fetch_add(1, std::memory_order_relaxed);
}

void sync_value() noexcept
{
    const game::View view = game::camera_view();
    if (static_cast<uint8_t>(view) == g_value_view.load(std::memory_order_relaxed))
        return;
    g_value_view.store(static_cast<uint8_t>(view), std::memory_order_relaxed);
    set_value_words(view == game::View::Studio ? "Studio"
                                                : (view == game::View::Shot ? "Shot" : "Game"));
    auto* w = reinterpret_cast<void*>(g_our_value.load(std::memory_order_relaxed));
    if (!w)
        return;
    if (game::text_widget_reload(w))
        g_value_refreshes.fetch_add(1, std::memory_order_relaxed);
    else
        g_value_faults.fetch_add(1, std::memory_order_relaxed);
}

// The bottom bar holds the camera label and photo mode's help line as texts of one box
// (vt 0x6312440). The help line is the game's to set while its own rows are selected; this
// walk names the widgets so the row can serve its own line later.
constexpr uint32_t kBarVtable = 0x0631'2440;
constexpr uint32_t kMaxBarTexts = 6;
std::atomic<uintptr_t> g_bar_text[kMaxBarTexts]{};
std::atomic<uint32_t> g_bar_key[kMaxBarTexts]{};

// A text widget's words: +0x190 is a refcounted string object, and the words hang off its
// second field (the game's own get_words does exactly this load).
bool widget_words(uintptr_t w, char* out, size_t cap) noexcept
{
    out[0] = '\0';
    const uintptr_t string = peek_ptr(w + 0x190);
    if (!string)
        return false;
    const uintptr_t words = peek_ptr(string + 8);
    if (!words)
        return false;
    char buf[80] = {};
    if (!core::guarded_copy(buf, words, sizeof buf - 1))
        return false;
    size_t n = 0;
    for (; n + 1 < cap && buf[n]; ++n)
        out[n] = (buf[n] >= 0x20 && buf[n] < 0x7F) ? buf[n] : '.';
    out[n] = '\0';
    return true;
}

bool is_text_class(uint32_t vt) noexcept
{
    return vt == kTextVtable || vt == kTextVariantA || vt == kTextVariantB;
}

void collect_texts(uintptr_t w, int depth, uintptr_t* out, uint32_t& n) noexcept
{
    if (!w || depth > 4 || n >= kMaxBarTexts)
        return;
    if (is_text_class(rva_of(peek_ptr(w)))) {
        out[n++] = w;
        return;
    }
    const uint32_t count = peek(w + kOffCount);
    for (uint32_t i = 0; i < count && i < 12 && n < kMaxBarTexts; ++i)
        collect_texts(child_at(w, i), depth + 1, out, n);
}

// Publishes the box's texts (once a second, from the report).
void refresh_bar_texts() noexcept
{
    const uintptr_t label = game::text_label_widget();
    if (!label)
        return;
    uintptr_t box = 0;
    for (uintptr_t cur = label; !box;) {
        cur = peek_ptr(cur + kOffParent);
        if (!cur)
            break;
        if (rva_of(peek_ptr(cur)) == kBarVtable)
            box = cur;
        else if (const uint32_t n = peek(cur + kOffCount); n > 4)
            break; // walked past a wide container: not the bar
    }
    if (!box)
        return;
    uintptr_t found[kMaxBarTexts]{};
    uint32_t n = 0;
    collect_texts(box, 0, found, n);
    bool changed = false;
    for (uint32_t i = 0; i < kMaxBarTexts; ++i) {
        const uintptr_t now = i < n ? found[i] : 0;
        if (g_bar_text[i].load(std::memory_order_relaxed) == now)
            continue;
        g_bar_text[i].store(now, std::memory_order_relaxed);
        g_bar_key[i].store(now ? peek(now + kOffLabel) : 0, std::memory_order_relaxed);
        changed = true;
    }
    if (!changed)
        return;
    char line[160] = "";
    int at = 0;
    for (uint32_t i = 0; i < kMaxBarTexts; ++i) {
        const uintptr_t w = g_bar_text[i].load(std::memory_order_relaxed);
        if (!w || at >= 130)
            continue;
        at += std::snprintf(line + at, sizeof line - static_cast<size_t>(at), " 0x%llX:%08X",
                            static_cast<unsigned long long>(w),
                            g_bar_key[i].load(std::memory_order_relaxed));
    }
    PSP_INFO("studio row: bottom bar texts%s", line);
}

// Logs the bar's keys and words when any of them changes (the help line follows the
// selection, so its words are what the row has to replace).
void bar_key_report() noexcept
{
    static uint32_t said_key[kMaxBarTexts]{};
    static char said_words[kMaxBarTexts][48]{};
    static bool first = true;
    char line[320] = "";
    int at = 0;
    bool changed = first;
    for (uint32_t i = 0; i < kMaxBarTexts; ++i) {
        const uintptr_t w = g_bar_text[i].load(std::memory_order_relaxed);
        if (!w)
            continue;
        const uint32_t key = peek(w + kOffLabel);
        char words[48];
        if (!widget_words(w, words, sizeof words))
            words[0] = '\0';
        if (key != said_key[i] || std::strcmp(words, said_words[i]) != 0) {
            said_key[i] = key;
            std::snprintf(said_words[i], sizeof said_words[i], "%s", words);
            changed = true;
        }
        if (at < 250)
            at += std::snprintf(line + at, sizeof line - static_cast<size_t>(at),
                                " 0x%llX:%08X \"%.28s\"", static_cast<unsigned long long>(w), key,
                                words);
    }
    if (!changed)
        return;
    first = false;
    PSP_INFO("studio row: bottom bar keys%s", line);
}

// --- Where the selection lives (diagnostics) ------------------------------------------
//
// No class we know carries the selected row, so a plain byte watch finds it: every 250 ms
// the list, the rows around ours and the list controller are compared with the previous
// sample, and dwords that changed to or from a small number (an index or a flag) are
// logged. Moving the selection up and down then names the field.
constexpr uint32_t kMaxWatch = 5;
struct Watch {
    const char* name = nullptr;
    uintptr_t at = 0;
    uint32_t size = 0;
    bool raw = false; // log every changed dword in hex (widget state, not an index)
    uint8_t bytes[0x400] = {};
};
Watch g_watch[kMaxWatch];
uint64_t g_watch_ms = 0;

void watch_target(uint32_t slot, const char* name, uintptr_t at, uint32_t size,
                  bool raw = false) noexcept
{
    if (slot >= kMaxWatch)
        return;
    if (size > sizeof(Watch::bytes))
        size = sizeof(Watch::bytes);
    Watch& w = g_watch[slot];
    if (w.name == name && w.at == at && w.size == size)
        return;
    w.name = name;
    w.at = at;
    w.size = size;
    w.raw = raw;
    if (!at || !core::guarded_copy(w.bytes, at, size)) {
        w.at = 0;
        w.size = 0;
        return;
    }
    PSP_INFO("studio row: watching %s 0x%llX (%u bytes)", name, static_cast<unsigned long long>(at),
             size);
}

void watch_poll() noexcept
{
    const uint64_t now = GetTickCount64();
    if (now - g_watch_ms < 250)
        return;
    g_watch_ms = now;
    for (Watch& w : g_watch) {
        if (!w.at || !w.size)
            continue;
        uint8_t fresh[sizeof(Watch::bytes)] = {};
        if (!core::guarded_copy(fresh, w.at, w.size)) {
            w.at = 0;
            w.size = 0;
            continue;
        }
        char line[240] = "";
        int at = 0;
        uint32_t found = 0;
        for (uint32_t off = 0; off + 4 <= w.size && found < 4; off += 4) {
            const auto before = *reinterpret_cast<const uint32_t*>(w.bytes + off);
            const auto after = *reinterpret_cast<const uint32_t*>(fresh + off);
            if (before == after)
                continue;
            if (!w.raw && before > 0x40 && after > 0x40)
                continue;
            ++found;
            if (w.raw)
                at += std::snprintf(line + at, sizeof line - static_cast<size_t>(at),
                                    " +0x%X %08X->%08X", off, before, after);
            else
                at += std::snprintf(line + at, sizeof line - static_cast<size_t>(at),
                                    " +0x%X %u->%u", off, before, after);
        }
        if (found)
            PSP_INFO("studio row: %s changed%s", w.name, line);
        std::memcpy(w.bytes, fresh, w.size);
    }
}

} // namespace

// The help line: the list's third ancestor holds it as its fourth child (a text widget, or a
// box with the text inside). Found fresh each time; 0 when the shape is not the one known.
uintptr_t help_widget(uintptr_t list) noexcept
{
    uintptr_t top = list;
    for (int i = 0; i < 3 && top; ++i)
        top = peek_ptr(top + kOffParent);
    if (!top || peek(top + kOffCount) < 4)
        return 0;
    const uintptr_t c = child_at(top, 3);
    if (!c)
        return 0;
    uintptr_t found[kMaxBarTexts]{};
    uint32_t n = 0;
    collect_texts(c, 0, found, n);
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t key = peek(found[i] + kOffLabel);
        if (key == 0 || key == kHelpKey)
            return found[i];
    }
    return 0;
}

// Camera thread: points the help line at our key while a Studio row is selected, and gives
// it back (key 0, the game's own literal) when the selection leaves our rows.
void sync_help(uintptr_t list, uint32_t focus) noexcept
{
    static uintptr_t s_widget = 0;
    const uint32_t shown = g_help_focus.load(std::memory_order_relaxed);
    if (focus == shown)
        return;
    const uintptr_t w = list ? help_widget(list) : 0;
    if (focus != UINT32_MAX && w) {
        g_help_focus.store(focus, std::memory_order_relaxed);
        if (peek(w + kOffLabel) != kHelpKey) {
            const uint32_t key = kHelpKey;
            core::guarded_store(w + kOffLabel, &key, sizeof key);
        }
        const bool ok = game::text_widget_reload(reinterpret_cast<void*>(w));
        if (s_widget != w)
            PSP_INFO("studio help: line widget 0x%llX, reload %s",
                     static_cast<unsigned long long>(w), ok ? "ok" : "failed");
        s_widget = w;
        return;
    }
    g_help_focus.store(UINT32_MAX, std::memory_order_relaxed);
    // Leaving our rows: the game has already set the next row's literal; the key only has
    // to stop overriding it.
    if (s_widget && (!w || w == s_widget) && peek(s_widget + kOffLabel) == kHelpKey) {
        const uint32_t zero = 0;
        core::guarded_store(s_widget + kOffLabel, &zero, sizeof zero);
    }
}

uint32_t menu_camera_frame(const input::Pad& pad, uintptr_t cam_obj) noexcept
{
    watch_poll();
    uint32_t hide = 0;
    uintptr_t list = g_row_list.load(std::memory_order_relaxed);
    // The row only exists while photo mode's screen does; a list that no longer answers as
    // photo mode's list belongs to a screen that is gone.
    if (list && !is_photo_list(list)) {
        g_row_list.store(0, std::memory_order_relaxed);
        list = 0;
    }
    if (list) {
        const uint32_t index = g_row_index.load(std::memory_order_relaxed);
        const uintptr_t row = index < peek(list + kOffCount) ? child_at(list, index) : 0;
        // The row reports its own focus: unfocused it is a plain row, and while the menu has
        // the cursor on it, it grows (height 131 -> 208 px, the list slides by 77 px). No
        // selected index exists on the list, so this is the signal to act on.
        bool focused = false;
        if (row) {
            const auto height = core::read<float>(row + kOffRowHeight);
            const auto y = core::read<float>(row + kOffRowY);
            const float idle = g_row_idle_height.load(std::memory_order_relaxed);
            focused = height && *height >= (idle > 0.0f ? idle + kRowFocusGrowth : 170.0f);
            if (focused != g_row_focused.load(std::memory_order_relaxed)) {
                g_row_focused.store(focused, std::memory_order_relaxed);
                PSP_INFO("studio row: %s (height %.0f, y %.0f, %u of %u)", focused ? "focused" : "not focused",
                         height ? *height : 0.0f, y ? *y : 0.0f, index, peek(list + kOffCount));
            }
        }
        // While the row is ours, left and right are this module's: photo mode's own menu
        // must not also act on them (the row is bound to the item it was built from).
        if (focused) {
            g_row_on.fetch_add(1, std::memory_order_relaxed);
            hide |= XINPUT_GAMEPAD_DPAD_LEFT | XINPUT_GAMEPAD_DPAD_RIGHT;
            if (pad.pressed & (XINPUT_GAMEPAD_DPAD_LEFT | XINPUT_GAMEPAD_DPAD_RIGHT)) {
                // Game, Studio, Shot (Shot only while a shot camera is locked), in a loop.
                const bool right = (pad.pressed & XINPUT_GAMEPAD_DPAD_RIGHT) != 0;
                const int count = game::camera_shot_locked() ? 3 : 2;
                const int now = static_cast<int>(game::camera_view());
                const int next = ((now < count ? now : 0) + (right ? 1 : count - 1)) % count;
                game::camera_set_view(static_cast<game::View>(next), cam_obj);
                g_toggles.fetch_add(1, std::memory_order_relaxed);
                static const char* const kViewNames[] = {"game", "studio", "shot"};
                PSP_INFO("studio row: %s -> %s camera", right ? "right" : "left", kViewNames[next]);
            }
        }
    }
    if (list) {
        const float idle = g_row_idle_height.load(std::memory_order_relaxed);
        uint32_t focused_x = UINT32_MAX;
        for (uint32_t i = 0; i < kExtras; ++i) {
            const uintptr_t xr = g_x_row[i].load(std::memory_order_relaxed);
            const uint32_t at = g_x_index[i].load(std::memory_order_relaxed);
            if (!xr || at >= peek(list + kOffCount) || child_at(list, at) != xr)
                continue;
            const auto height = core::read<float>(xr + kOffRowHeight);
            if (height && *height >= (idle > 0.0f ? idle + kRowFocusGrowth : 170.0f))
                focused_x = i;
        }
        if (focused_x != g_x_focused.exchange(focused_x, std::memory_order_relaxed) &&
            focused_x != UINT32_MAX)
            PSP_INFO("studio row: %s focused", kExtraSpecs[focused_x].label);
        if (focused_x != UINT32_MAX) {
            hide |= XINPUT_GAMEPAD_DPAD_LEFT | XINPUT_GAMEPAD_DPAD_RIGHT;
            if (pad.pressed & XINPUT_GAMEPAD_DPAD_RIGHT)
                step_extra(focused_x, 1, cam_obj);
            else if (pad.pressed & XINPUT_GAMEPAD_DPAD_LEFT)
                step_extra(focused_x, -1, cam_obj);
        }
    }
    sync_help(list, g_row_focused.load(std::memory_order_relaxed)
                        ? 100u
                        : g_x_focused.load(std::memory_order_relaxed));
    sync_value();
    sync_extras();
    sync_switch(game::camera_view() != game::View::Game);
    return hide;
}

bool menu_is_our_key(uint32_t key) noexcept
{
    bool value = false;
    return key == kRowLabelKey || key == kRowValueKey || extra_of_key(key, value) >= 0;
}

std::atomic<uint32_t> g_fx_seen{0};
std::atomic<uint32_t> g_fx_chain[3]{};
std::atomic<uint32_t> g_fx_match{0};
std::atomic<uint32_t> g_store_calls{0};

int32_t menu_key_store(void* dst, uint32_t before, uint32_t wanted, int32_t result) noexcept
{
    g_store_calls.fetch_add(1, std::memory_order_relaxed);
    const auto f = reinterpret_cast<uintptr_t>(dst);
    (void)wanted;
    static thread_local bool t_adopting = false;
    const uintptr_t pending = g_pending_list.load(std::memory_order_relaxed);
    if (pending && !t_adopting && !g_row_list.load(std::memory_order_relaxed)) {
        // The store has run: the field holds the key it resolved (its second argument is the
        // source object, not a key).
        const uint32_t stored = peek(f);
        bool effects = false;
        for (const uint32_t known : kEffectsKeys)
            effects |= known == stored;
        if (effects) {
            g_fx_seen.fetch_add(1, std::memory_order_relaxed);
            const uintptr_t p1 = peek_ptr(f - kOffLabel + kOffParent);
            const uintptr_t p2 = peek_ptr(p1 + kOffParent);
            g_fx_chain[0].store(rva_of(peek_ptr(p1)), std::memory_order_relaxed);
            g_fx_chain[1].store(rva_of(peek_ptr(p2)), std::memory_order_relaxed);
            g_fx_chain[2].store(rva_of(peek_ptr(peek_ptr(p2 + kOffParent))),
                                std::memory_order_relaxed);
            g_fx_match.store(peek_ptr(p2 + kOffParent) == pending ? 1 : 0,
                             std::memory_order_relaxed);
        }
        // text -> label grid -> row -> list
        if (effects && peek_ptr(peek_ptr(peek_ptr(f - kOffLabel + kOffParent) + kOffParent) +
                                kOffParent) == pending) {
            t_adopting = true;
            __try {
                PSP_INFO("studio row: last tab recognised by key %08X", stored);
                adopt_row(reinterpret_cast<void*>(
                              g_pending_controller.load(std::memory_order_relaxed)),
                          pending);
            } __except (note_fault(GetExceptionInformation())) {
                g_last_fail.store(14, std::memory_order_relaxed);
            }
            t_adopting = false;
            g_pending_list.store(0, std::memory_order_relaxed);
        }
    }
    const uintptr_t label = g_our_label.load(std::memory_order_relaxed);
    const uintptr_t value = g_our_value.load(std::memory_order_relaxed);
    const uint32_t ours = (label && f == label + kOffLabel)   ? kRowLabelKey
                          : (value && f == value + kOffLabel) ? kRowValueKey
                                                              : extra_key_of_text(f - kOffLabel);
    if (!ours)
        return result;
    core::guarded_store(f, &ours, sizeof ours);
    g_label_hits.fetch_add(1, std::memory_order_relaxed);
    return before == ours ? 1 : 2;
}

// --- Photo mode's camera reset, and autofocus on the Focus Distance slider ---------------
// A prompt-bar action or a menu row is an input-message object that, on its button, sends the
// photo-mode script an event through its send call (class vf9, 0x22F8EB0): +0x8 the channel
// (the photo-mode script's name hash), +0x10 the event, then (a2, a3 = the widget, a4 = the
// input) and a5, a value. The camera reset sends RESET_CAMERA. A slider row sends its row index
// as the event and a5 = the step change (+1 / -1); the script moves the row by that much, clamps
// it, and pushes the result to the slider, its readout and the camera (found live, Dec 18).
// The reset's button (L3 on a pad) is Autofocus now: its event is not sent; instead autofocus
// sends the Focus Distance row's event through the same call, as two step changes (all the
// way down, then up to the wanted step), so the script itself moves the slider.
constexpr uint32_t kEventSendRva = 0x022F'8EB0;
inline constexpr uint8_t kEventSendBytes[] = {0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x56, 0x57,
                                              0x55, 0x53, 0x48, 0x83, 0xEC, 0x50, 0x48, 0x8B};
constexpr uint32_t kResetCameraEvent = 0xCA85'07D9; // joaat("RESET_CAMERA")
constexpr uint32_t kFocusRowEvent = 0x11;            // the Camera tab's Focus Distance row
using EventSendFn = int32_t(void* self, uint64_t a2, void* a3, uint32_t a4, uint32_t a5);
EventSendFn* g_event_send_orig = nullptr;
std::atomic<uint32_t> g_resets_blocked{0};

// The last photo-mode send seen this session: its object (copied) and arguments. Only the
// thread that sent it uses it.
struct SendCtx {
    alignas(16) uint8_t obj[0x40];
    uint64_t a2;
    void* a3;
    uint32_t a4;
    DWORD tid;
    bool valid;
};
SendCtx g_send{};
std::atomic<uint32_t> g_pending_focus{0}; // wanted step + 1, sent at the next chance
std::atomic<uint32_t> g_session{0};
uint32_t g_send_session = 0;

bool send_focus_step(uint32_t step) noexcept
{
    if (!g_send.valid || g_send.tid != GetCurrentThreadId() ||
        g_send_session != g_session.load(std::memory_order_relaxed))
        return false;
    alignas(16) uint8_t obj[sizeof g_send.obj];
    std::memcpy(obj, g_send.obj, sizeof obj);
    const uint32_t ev = kFocusRowEvent, zero = 0;
    std::memcpy(obj + 0x10, &ev, 4);
    std::memcpy(obj + 0x14, &zero, 4);
    __try {
        g_event_send_orig(obj, g_send.a2, g_send.a3, g_send.a4, static_cast<uint32_t>(-static_cast<int32_t>(studio::kFocusSteps)));
        g_event_send_orig(obj, g_send.a2, g_send.a3, g_send.a4, step);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        PSP_WARN("autofocus: Focus Distance event faulted");
        g_send.valid = false;
        return false;
    }
    PSP_DEBUG("autofocus: Focus Distance slider moved to step %u", step);
    return true;
}

int32_t event_send_detour(void* self, uint64_t a2, void* a3, uint32_t a4, uint32_t a5)
{
    const auto o = reinterpret_cast<uintptr_t>(self);
    if (peek(o + 0x8) != kPhotoScriptHash)
        return g_event_send_orig(self, a2, a3, a4, a5);
    if (core::guarded_copy(g_send.obj, o, sizeof g_send.obj)) {
        g_send.a2 = a2;
        g_send.a3 = a3;
        g_send.a4 = a4;
        g_send.tid = GetCurrentThreadId();
        g_send.valid = true;
        g_send_session = g_session.load(std::memory_order_relaxed);
    }
    if (peek(o + 0x10) == kResetCameraEvent) {
        if (g_resets_blocked.fetch_add(1, std::memory_order_relaxed) < 3)
            PSP_INFO("autofocus: photo mode's camera reset not sent (its button is Autofocus)");
        if (const uint32_t pend = g_pending_focus.exchange(0, std::memory_order_relaxed))
            send_focus_step(pend - 1);
        return 0;
    }
    return g_event_send_orig(self, a2, a3, a4, a5);
}

bool menu_install() noexcept
{
    if (!core::hook("prompt event send", kEventSendRva, &event_send_detour, &g_event_send_orig,
                    kEventSendBytes))
        PSP_WARN("autofocus: prompt event send does not match this build; L3 still resets the camera");
    if (!core::hook("list refill", kRefillRva, &refill_detour, &g_refill_orig, kRefillBytes)) {
        PSP_WARN("studio menu: list refill does not match this build; rows are not mapped");
        return false;
    }
    // The row's own strings: the resolver every TEXT widget asks for its +0x198 key.
    if (!core::hook("text lookup", kTextLookupRva, &lookup_detour, &g_lookup_orig,
                    kTextLookupBytes))
        PSP_WARN("studio menu: text lookup does not match this build; the Studio row keeps the "
                 "screen mod's strings");
    g_clone_ok = core::image_matches(kDeepCloneRva, kDeepCloneBytes) &&
                 core::image_matches(kInitWidgetRva, kInitWidgetBytes) &&
                 core::image_matches(kAssignIdRva, kAssignIdBytes) &&
                 core::image_matches(kInsertChildRva, kInsertChildBytes) &&
                 core::image_matches(kTextRefreshRva, kTextRefreshBytes);
    if (!core::image_matches(kSetLabelRva, kSetLabelBytes) ||
        !core::hook("menu row build", kBuildRowRva, &build_detour, &g_build_orig,
                    kBuildRowBytes) ||
        !core::hook("row visible store", kBoolStoreRva, &bool_store_detour, &g_bool_store_orig,
                    kBoolStoreBytes) ||
        !core::hook("menu fill", kFillRva, &fill_detour, &g_fill_orig, kFillBytes) ||
        !core::hook("menu clear", kClearRva, &clear_detour, &g_clear_orig, kClearBytes) ||
        !core::hook("menu remove range", kRemoveRangeRva, &remove_detour, &g_remove_orig,
                    kRemoveRangeBytes) ||
        !core::hook("menu command", kCommandRva, &command_detour, &g_command_orig,
                    kCommandBytes) ||
        !core::hook("text label set", kSetLabelRva, &set_label_detour, &g_set_label_orig,
                    kSetLabelBytes) ||
        !core::hook("text keys set", kSetTwoRva, &set_two_detour, &g_set_two_orig,
                    kSetTwoBytes))
        PSP_WARN("studio menu: fill hooks unavailable; no Studio row");
    PSP_INFO("studio menu: watching list refills (row cloning %s)",
             g_clone_ok ? "ready" : "unavailable: bytes differ");
    return true;
}

void menu_tick() noexcept
{
    static uint32_t reported = 0;
    static uint64_t reported_refills = 0;
    const uint32_t at = g_ring_at.load(std::memory_order_relaxed);
    if (at == reported)
        return;
    const uint32_t from = reported % kRing;
    const uint32_t to = at % kRing;
    reported = at;
    for (uint32_t i = from; i != to; i = (i + 1) % kRing) {
        const Seen& s = g_ring[i];
        char labels[64] = "";
        if (s.texts) {
            int n = 0;
            for (uint32_t k = 0; k < s.texts && k < 4; ++k)
                n += std::snprintf(labels + n, sizeof(labels) - n, " %08X", s.labels[k]);
        }
        PSP_DEBUG("studio menu: rva 0x%X refilled to %u children (parent rva 0x%X), %u text%s",
                 s.vtable, s.count, s.parent, s.texts, labels);
        for (uint32_t k = 0; k < 4 && k < s.count; ++k)
            PSP_DEBUG("studio menu:   child %u class 0x%X text keys %08X / %08X", k, s.child_vt[k],
                     s.key1[k], s.key2[k]);
    }
    static uint32_t said_rows = 0, said_fail = 0;
    const uint32_t rows = g_rows_added.load(std::memory_order_relaxed);
    const uint32_t fail = g_last_fail.load(std::memory_order_relaxed);
    if (rows != said_rows || fail != said_fail) {
        said_rows = rows;
        said_fail = fail;
        PSP_INFO("studio menu: Studio rows appended %u, last failure step %u (fault 0x%08X at "
                 "rva 0x%X, stage %u)",
                 rows, fail, g_fault_code.load(std::memory_order_relaxed),
                 g_fault_rva.load(std::memory_order_relaxed),
                 g_fault_stage.load(std::memory_order_relaxed));
    }
    static uint32_t said_inserts = 0;
    const uint32_t inserts = g_list_inserts.load(std::memory_order_relaxed);
    if (inserts != said_inserts) {
        said_inserts = inserts;
        PSP_INFO("studio menu: %u photo list fills (last size %d)", inserts,
                 g_last_index.load(std::memory_order_relaxed));
    }
    const uint64_t refills = g_refills.load(std::memory_order_relaxed);
    if (refills - reported_refills >= 500) {
        reported_refills = refills;
        PSP_INFO("studio menu: %llu refills seen", static_cast<unsigned long long>(refills));
    }
}

void menu_report() noexcept
{
    PSP_INFO("studio row: switch parts 0x%llX, %u switch writes, kept visible %u, host row 0x%llX visible %u",
             static_cast<unsigned long long>(g_switch_part[0].load()), g_switch_sets.load(),
             g_kept_visible.load(), static_cast<unsigned long long>(g_host_row.load()),
             g_host_row.load() ? peek(g_host_row.load() + kOffRowVisible) & 0xFF : 0);
    PSP_INFO("studio row: key stores %u, last-tab keys seen %u, chain 0x%X/0x%X/0x%X, list "
             "match %u, pending 0x%llX",
             g_store_calls.load(), g_fx_seen.load(), g_fx_chain[0].load(), g_fx_chain[1].load(),
             g_fx_chain[2].load(), g_fx_match.load(),
             static_cast<unsigned long long>(g_pending_list.load()));
    const uintptr_t label = g_our_label.load(std::memory_order_relaxed);
    const uintptr_t list = g_row_list.load(std::memory_order_relaxed);
    PSP_INFO("studio menu: cmds %u/%u/%u/%u/%u/%u/%u/%u, row removed %u, rows added %u, last "
             "fill %u+%u, item key @%u, label sets %u (last key %08X), label 0x%llX now %08X fault 0x%X@0x%X",
             g_cmd_count[0].load(), g_cmd_count[1].load(), g_cmd_count[2].load(),
             g_cmd_count[3].load(), g_cmd_count[4].load(), g_cmd_count[5].load(),
             g_cmd_count[6].load(), g_cmd_count[7].load(), g_removed.load(),
             g_rows_added.load(), g_fill_first.load(), g_fill_count.load(), g_item_key_off.load(),
             g_label_hits.load(), g_label_seen_key.load(),
             static_cast<unsigned long long>(label), label ? peek(label + kOffLabel) : 0,
             g_fault_code.load(), g_fault_rva.load());
    PSP_INFO("studio row: at %u of list 0x%llX, %s, value 0x%llX key %s, studio %s, %u frames "
             "focused, %u switches, value refreshed %u/%u, %u adopted",
             g_row_index.load(), static_cast<unsigned long long>(list),
             g_row_focused.load(std::memory_order_relaxed) ? "focused" : "not focused",
             static_cast<unsigned long long>(g_our_value.load()),
             g_our_value.load() ? (peek(g_our_value.load() + kOffLabel) == kRowValueKey ? "ours" : "?" )
                                : "-",
             game::camera_studio_on() ? "camera" : "not in use", g_row_on.load(), g_toggles.load(),
             g_value_refreshes.load(), g_value_faults.load(), g_rows_adopted.load());
    refresh_bar_texts();
    bar_key_report();
    // What the selection watch looks at: the list, our own row and its background (in hex,
    // since a hover shows as widget state, not an index), the scroll above it and the
    // controller that filled them.
    if (list) {
        watch_target(0, "list", list, 0x1C0);
        const uint32_t index = g_row_index.load(std::memory_order_relaxed);
        const uintptr_t row = index < peek(list + kOffCount) ? child_at(list, index) : 0;
        if (row) {
            watch_target(1, "our row", row, 0x1E8, true);
            if (const uintptr_t bg = child_at(row, 0))
                watch_target(2, "our background", bg, 0x140, true);
            if (const auto y = core::read<float>(row + 0xAC))
                PSP_INFO("studio row: our row sits at y %.1f (%.1f rows down)", *y, *y / 128.0f);
        }
        const uintptr_t scroll = peek_ptr(list + kOffParent);
        if (scroll)
            watch_target(3, "scroll", scroll, 0x200);
        if (const uintptr_t controller = g_controller.load(std::memory_order_relaxed))
            watch_target(4, "controller", controller, 0x40);
    }
    // The chain above our list, with the two dwords worth watching on each class: if a
    // cursor ever shows up outside the row, this line says where it is.
    {
        char line[240] = "";
        int at = 0;
        uintptr_t cur = list;
        for (int hop = 0; hop < 16 && cur && at < 190; ++hop) {
            cur = peek_ptr(cur + kOffParent);
            if (!cur)
                break;
            at += std::snprintf(line + at, sizeof line - static_cast<size_t>(at), " 0x%X:%u/%u",
                                rva_of(peek_ptr(cur)), peek(cur + 0x33C), peek(cur + 0x1B8));
        }
        PSP_INFO("studio row: above the list%s", line);
    }
}

bool menu_set_focus_step(uint32_t step) noexcept
{
    if (step > kFocusSteps)
        step = kFocusSteps;
    if (send_focus_step(step))
        return true;
    // Not on the menu's thread (or nothing sent yet): the next send on it carries it.
    g_pending_focus.store(step + 1, std::memory_order_relaxed);
    PSP_DEBUG("autofocus: Focus Distance step %u queued for the menu's thread (this tid %lu, menu %lu)",
             step, GetCurrentThreadId(), g_send.valid ? g_send.tid : 0ul);
    return false;
}

void menu_session_start() noexcept
{
    g_session.fetch_add(1, std::memory_order_relaxed);
    g_pending_focus.store(0, std::memory_order_relaxed);
}

} // namespace studio
