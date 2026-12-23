#include "game/text_label.hpp"

#include "studio/menu.hpp"
#include "core/hooks.hpp"
#include "core/image.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <cstring>
#include <optional>
#include <vector>

namespace game {
namespace {

// joaat("PSP_CAMERA"): the label our screen asset shows in the top-right corner.
constexpr uint32_t kCameraLabel = 0xC7B99E25u;
// The lookup's table selector for "any loaded table".
constexpr uint64_t kAnyTable = 0xFFFFFFFF00000000ull;

struct TextEntry {
    const void* const* vtable;
    const char* words;
};

using LockFn = void (*)(void* lock);
using FindEntryFn = TextEntry* (*)(uint64_t* selector, uint32_t label, bool is_hash, void* unused);

struct Game {
    void* text_lock = nullptr;
    LockFn lock = nullptr;
    LockFn unlock = nullptr;
    FindEntryFn find_entry = nullptr;
    const void* get_words = nullptr; // vtable slot 1 of a plain text entry
};

Game g_game{};
bool g_ready = false;

// The words the game reads. Never freed: the module stays loaded while it has hooks,
// and a reloaded copy points the entry at its own buffer.
constexpr size_t kWordsCap = 48;
alignas(64) char g_words[kWordsCap] = "Game camera";
std::atomic<uint64_t> g_last_tick{0};
// Bumped on every change of the words; the widget catches up on its own thread.
std::atomic<uint32_t> g_generation{1};
bool g_reported = false;

// A byte pattern with wildcards, written as hex pairs and "??".
struct Pattern {
    std::vector<int> bytes; // -1 = any
};

Pattern parse(const char* text)
{
    Pattern p;
    for (const char* c = text; *c;) {
        if (*c == ' ') {
            ++c;
            continue;
        }
        if (c[0] == '?') {
            p.bytes.push_back(-1);
            c += (c[1] == '?') ? 2 : 1;
            continue;
        }
        char hex[3] = {c[0], c[1], 0};
        p.bytes.push_back(static_cast<int>(std::strtoul(hex, nullptr, 16)));
        c += 2;
    }
    return p;
}

bool matches_at(const uint8_t* at, const Pattern& p) noexcept
{
    for (size_t i = 0; i < p.bytes.size(); ++i)
        if (p.bytes[i] >= 0 && at[i] != static_cast<uint8_t>(p.bytes[i]))
            return false;
    return true;
}

// Every match of `p` in the image's committed, executable pages (at most 2 are kept).
int scan(const Pattern& p, uintptr_t& first) noexcept
{
    const core::Image& img = core::image();
    int found = 0;
    uintptr_t at = img.base;
    const uintptr_t end = img.base + img.size;
    while (at < end) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery(reinterpret_cast<void*>(at), &mbi, sizeof(mbi)))
            break;
        const uintptr_t region = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        const uintptr_t region_end = std::min<uintptr_t>(region + mbi.RegionSize, end);
        const DWORD exec = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                           PAGE_EXECUTE_WRITECOPY;
        if (mbi.State == MEM_COMMIT && (mbi.Protect & exec) && !(mbi.Protect & PAGE_GUARD)) {
            const auto* bytes = reinterpret_cast<const uint8_t*>(region);
            const size_t n = region_end - region;
            for (size_t i = 0; i + p.bytes.size() <= n; ++i) {
                if (matches_at(bytes + i, p)) {
                    if (found++ == 0)
                        first = region + i;
                }
            }
        }
        at = region_end;
    }
    return found;
}

// The target of a rel32 whose 4 bytes sit at `at + off`.
std::optional<uintptr_t> rel32(uintptr_t at, uint32_t off) noexcept
{
    const auto disp = core::read<int32_t>(at + off);
    if (!disp)
        return std::nullopt;
    return at + off + 4 + static_cast<intptr_t>(*disp);
}

// True when the function at `at` starts with `pattern`, or starts with a jump because
// another mod (or the runner) hooked it: the call still reaches the same function.
bool expect(const char* name, uintptr_t at, const char* pattern) noexcept
{
    const Pattern p = parse(pattern);
    std::vector<uint8_t> have(p.bytes.size());
    if (!core::guarded_copy(have.data(), at, have.size()))
        return false;
    if (matches_at(have.data(), p))
        return true;
    const bool hooked = have[0] == 0xE9 || (have[0] == 0xFF && have[1] == 0x25) ||
                        (have[0] == 0x48 && have[1] == 0xB8 && have[10] == 0xFF && have[11] == 0xE0);
    PSP_INFO("camera label: %s at rva 0x%llX starts %02X %02X %02X %02X %02X %02X%s", name,
             static_cast<unsigned long long>(at - core::image().base), have[0], have[1], have[2],
             have[3], have[4], have[5], hooked ? " (hooked by another mod; used as is)" : "");
    return hooked;
}

// Calls with the text lock held; SEH so a bad entry turns the feature off instead of
// taking the game down.
enum class Point { kFailed, kAlready, kPointed, kMissing, kOtherType };

Point point_entry(const char*& original) noexcept
{
    Point result = Point::kFailed;
    __try {
        g_game.lock(g_game.text_lock);
        uint64_t selector = kAnyTable;
        TextEntry* e = g_game.find_entry(&selector, kCameraLabel, true, nullptr);
        if (!e) {
            result = Point::kMissing;
        } else if (!e->vtable || e->vtable[1] != g_game.get_words) {
            result = Point::kOtherType;
        } else if (e->words == g_words) {
            result = Point::kAlready;
        } else {
            original = e->words;
            e->words = g_words;
            result = Point::kPointed;
        }
        g_game.unlock(g_game.text_lock);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        result = Point::kFailed;
    }
    return result;
}

} // namespace

bool text_label_init() noexcept
{
    // Patterns and offsets as in VISE's own profile for this build (hooks.text_labels).
    uintptr_t exists = 0;
    const int n = scan(parse("56 57 53 48 83 EC 30 48 8D 3D ?? ?? ?? ?? 89 CE 48 89 F9 E8 ?? ?? ?? ?? "
                             "48 B8 00 00 00 00 FF FF FF FF"),
                       exists);
    uintptr_t get_words = 0;
    const int m = scan(parse("48 8B 41 08 C5 F8 57 C0 49 89 40 18 C4 C1 78 11 00 66 41 C7 40 10 00 00 "
                             "48 83 79 08 00 0F 95 C0 C3"),
                       get_words);
    if (n != 1 || m != 1) {
        PSP_WARN("camera label: text table functions not found (%d, %d matches); label stays fixed", n, m);
        return false;
    }
    const auto lock = rel32(exists, 0x14);
    const auto words_of = rel32(exists, 0x30);
    const auto unlock = rel32(exists, 0x3E);
    const auto text_lock = rel32(exists, 0x0A);
    const std::optional<uintptr_t> find_entry = words_of ? rel32(*words_of, 0x0D) : std::nullopt;
    if (!lock || !words_of || !unlock || !text_lock || !find_entry ||
        !expect("lock", *lock, "41 57 41 56 56 57 55 53 48 83 EC 28 8B 69 1C 48") ||
        !expect("words_of", *words_of, "56 57 53 48 83 EC 40 45 31 C9 31 F6 E8 ?? ?? ?? ??") ||
        !expect("unlock", *unlock, "48 8B 01 FF 49 10 75 ?? 49 B8 00 00 00 00 FF FF") ||
        !expect("find_entry", *find_entry, "41 57 41 56 41 55 41 54 56 57 55 53 48 83 EC 78 C5 F9 7F 74 24 60")) {
        PSP_WARN("camera label: text table functions do not match this build; label stays fixed");
        return false;
    }
    const core::Image& img = core::image();
    g_game.text_lock = reinterpret_cast<void*>(*text_lock);
    g_game.lock = reinterpret_cast<LockFn>(*lock);
    g_game.unlock = reinterpret_cast<LockFn>(*unlock);
    g_game.find_entry = reinterpret_cast<FindEntryFn>(*find_entry);
    g_game.get_words = reinterpret_cast<const void*>(get_words);
    g_ready = true;
    PSP_INFO("camera label: text table at rva 0x%llX (lock 0x%llX, find 0x%llX)",
             static_cast<unsigned long long>(*text_lock - img.base),
             static_cast<unsigned long long>(*lock - img.base),
             static_cast<unsigned long long>(*find_entry - img.base));
    return true;
}

void text_label_tick() noexcept
{
    if (!g_ready)
        return;
    const uint64_t now = GetTickCount64();
    if (now - g_last_tick.load(std::memory_order_relaxed) < 1000)
        return;
    g_last_tick.store(now, std::memory_order_relaxed);

    const char* original = nullptr;
    switch (point_entry(original)) {
    case Point::kPointed:
        PSP_INFO("camera label: words now ours (game's were \"%.47s\")",
                 original ? original : "(null)");
        g_reported = false;
        break;
    case Point::kAlready:
        break;
    case Point::kMissing:
        if (!g_reported)
            PSP_WARN("camera label: label not in the loaded text tables (screen mod not installed?)");
        g_reported = true;
        break;
    case Point::kOtherType:
        if (!g_reported)
            PSP_WARN("camera label: label is not a plain text entry; left alone");
        g_reported = true;
        break;
    case Point::kFailed:
        PSP_WARN("camera label: fault while pointing the label; turned off");
        g_ready = false;
        break;
    }
}

void text_label_set(const char* words) noexcept
{
    char next[kWordsCap] = {};
    for (size_t i = 0; i + 1 < kWordsCap && words[i]; ++i)
        next[i] = words[i];
    if (std::memcmp(next, g_words, kWordsCap) == 0)
        return;
    // Write the tail first and the first byte last, so a reader mid-update sees an
    // empty string rather than a mix of the two.
    g_words[0] = '\0';
    std::atomic_thread_fence(std::memory_order_release);
    std::memcpy(g_words + 1, next + 1, kWordsCap - 1);
    std::atomic_thread_fence(std::memory_order_release);
    g_words[0] = next[0];
    g_generation.fetch_add(1, std::memory_order_release);
}

// --- Live refresh of the widget showing the label --------------------------------
//
// A text widget resolves its label once: the predicate 0x00B853F0 says "keep the
// cached string" while +0x190 holds one and the mode byte +0x1DC is 0 or 1. The
// predicate is hooked to say "resolve again" for our label only, and when the words
// change the widget is refreshed on its own thread, from its per-widget poll (vfunc
// +0x1D0, 0x0066B230). Nothing else of the widget is touched.

namespace {

constexpr uint32_t kTextVtable = 0x061A'2C90;
constexpr uint32_t kOffString = 0x190, kOffLabel = 0x198, kOffParent = 0x070;

inline constexpr uint8_t kPollBytes[] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x30, 0x48,
                                         0x8B, 0xB9, 0x88, 0x00, 0x00, 0x00, 0x48, 0x89};
inline constexpr uint8_t kSetHashBytes[] = {0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x28,
                                            0x48, 0x8B, 0xB9, 0x90, 0x01, 0x00, 0x00, 0x89};
inline constexpr uint8_t kInvalidateBytes[] = {0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x8B,
                                               0x81, 0x4C, 0x01, 0x00, 0x00, 0x48, 0x89, 0xCE};
inline constexpr uint8_t kAnnounceBytes[] = {0x56, 0x57, 0x48, 0x83, 0xEC, 0x38, 0x4C, 0x8D,
                                             0x44, 0x24, 0x24, 0x48, 0x8D, 0x74, 0x24, 0x30};
constexpr uint32_t kInvalidateRva = 0x0076'C100, kAnnounceRva = 0x00B8'5100;
inline constexpr uint8_t kPredBytes[] = {0x85, 0xD2, 0x0F, 0x95, 0xC0, 0x41, 0x80, 0xF8,
                                        0x01, 0x77, 0x0D, 0x85, 0xD2, 0x0F, 0x95, 0xC2};
inline constexpr uint8_t kRefreshBytes[] = {0x56, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x89, 0xCE,
                                            0xE8, 0x43, 0x00, 0x00, 0x00, 0x48, 0x89, 0xF1};
// The label store: (field address, value, type, flags) -> 1 unchanged / 2 changed. Its only
// caller is the property apply, and for a text property the field address is the label's.
inline constexpr uint8_t kStoreBytes[] = {0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x53, 0x48,
                                          0x83, 0xEC, 0x50, 0x48, 0x89, 0xCE, 0x48, 0x85};
constexpr uint32_t kPollRva = 0x0066'B230, kPredRva = 0x00B8'53F0, kSetHashRva = 0x00B8'5160,
                   kRefreshRva = 0x00B8'51E0, kStoreRva = 0x011C'63A0;

using PollFn = uint64_t(uintptr_t w);
using RefreshFn = uint8_t (*)(uintptr_t w);
using InvalidateFn = void (*)(uintptr_t w, uint32_t mask);
using AnnounceFn = void (*)(uintptr_t w, uint32_t what);
using SetHashFn = void (*)(uintptr_t w, uint32_t notify);
using StoreFn = int32_t(void* dst, uint64_t value, uint64_t type, uint8_t flags);

PollFn* g_poll_orig = nullptr;
RefreshFn g_refresh = nullptr;
SetHashFn g_set_hash = nullptr;
InvalidateFn g_invalidate = nullptr;
AnnounceFn g_announce = nullptr;
StoreFn* g_store_orig = nullptr;
// Set by the camera thread each frame; the widget is only touched while photo mode's
// camera runs, never while its screen is being taken down.
std::atomic<uint64_t> g_camera_seen_ms{0};
uintptr_t g_text_vtable = 0;
std::atomic<uint32_t> g_shown_generation{0};
std::atomic<uint64_t> g_polls{0};
std::atomic<uint64_t> g_rebinds{0};
std::atomic<uintptr_t> g_widget{0};

// The predicate "does this widget need to resolve its label again?" answers yes for
// our label only, so a refresh always reads the current words.
using PredFn = uint64_t(void* old_string, uint32_t hash, uint32_t mode);
PredFn* g_pred_orig = nullptr;

uint64_t pred_detour(void* old_string, uint32_t hash, uint32_t mode)
{
    // The camera label, and the Studio row's own keys: both are words this plugin writes
    // while the screen is up, so their widgets must always resolve again.
    if (hash == kCameraLabel || studio::menu_is_our_key(hash))
        return 1;
    return g_pred_orig(old_string, hash, mode);
}

// As 05d gives it: adopt the newly resolved string (the old one is released by the
// game), then format and mark the widget dirty.
// The same steps as the game's own label setter (0x022DD890) after its "unchanged"
// check: re-bind with notify, refresh, and when the refresh reports no change of
// layout, still mark the widget dirty (0x600) so it is redrawn; then announce 'Text'.
// The last build skipped the dirty mark and the announce, so the words only reached
// the screen at the next UI event.
bool refresh(uintptr_t w) noexcept
{
    __try {
        g_set_hash(w, 1);
        if (!g_refresh(w))
            g_invalidate(w, 0x600);
        g_announce(w, 0xB5A7CD47u);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// True only for a live text widget that still shows our label and still has a parent.
// The parent check is the teardown guard: photo mode's screen is unparented before it is
// freed, so a widget on its way out never passes.
bool widget_is_ours(uintptr_t w) noexcept
{
    if (!w)
        return false;
    __try {
        return *reinterpret_cast<const uintptr_t*>(w) == g_text_vtable &&
               *reinterpret_cast<const uint32_t*>(w + kOffLabel) == kCameraLabel &&
               *reinterpret_cast<const void* const*>(w + kOffParent) != nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// One refresh per change of the words, whoever calls it.
std::atomic<uint32_t> g_not_ours{0};
std::atomic<uint32_t> g_not_ours_key{0};

void maybe_refresh(uintptr_t w) noexcept
{
    if (!widget_is_ours(w)) {
        if (w && g_shown_generation.load(std::memory_order_relaxed) !=
                     g_generation.load(std::memory_order_relaxed)) {
            uint32_t key = 0;
            core::guarded_copy(&key, w + kOffLabel, sizeof key);
            g_not_ours_key.store(key, std::memory_order_relaxed);
            if (g_not_ours.fetch_add(1, std::memory_order_relaxed) == 0)
                PSP_WARN("camera label: widget 0x%llX no longer shows our label (key %08X)",
                         static_cast<unsigned long long>(w), key);
        }
        return;
    }
    const uint32_t gen = g_generation.load(std::memory_order_acquire);
    if (g_shown_generation.load(std::memory_order_relaxed) == gen)
        return;
    g_shown_generation.store(gen, std::memory_order_relaxed);
    if (refresh(w))
        g_rebinds.fetch_add(1, std::memory_order_relaxed);
    else
        PSP_WARN("camera label: fault while refreshing the widget");
}

uint64_t poll_detour(uintptr_t w)
{
    const uint64_t r = g_poll_orig(w);
    if (!widget_is_ours(w))
        return r;
    g_polls.fetch_add(1, std::memory_order_relaxed);
    if (g_widget.exchange(w, std::memory_order_relaxed) != w)
        PSP_INFO("camera label: widget found by the poll (string %s)",
                 *reinterpret_cast<const uintptr_t*>(w + kOffString) ? "cached" : "empty");
    if (GetTickCount64() - g_camera_seen_ms.load(std::memory_order_relaxed) > 250)
        return r;
    maybe_refresh(w);
    return r;
}

// Runs for every text property write in the game (a few thousand per session), so it does
// nothing but one guarded dword read. It is how the widget is found: the screen assigns the
// label when it is built, which is exactly when the store writes our key.
int32_t store_detour(void* dst, uint64_t value, uint64_t type, uint8_t flags)
{
    uint32_t before = 0;
    core::guarded_copy(&before, reinterpret_cast<uintptr_t>(dst), sizeof before);
    const int32_t r = studio::menu_key_store(dst, before, static_cast<uint32_t>(value),
                                             g_store_orig(dst, value, type, flags));
    if (r != 2)
        return r;
    uint32_t written = 0;
    if (!core::guarded_copy(&written, reinterpret_cast<uintptr_t>(dst), sizeof written))
        return r;
    if (written != kCameraLabel)
        return r;
    const uintptr_t w = reinterpret_cast<uintptr_t>(dst) - kOffLabel;
    if (!widget_is_ours(w))
        return r;
    if (g_widget.exchange(w, std::memory_order_relaxed) != w)
        PSP_INFO("camera label: widget found at the label store");
    return r;
}

} // namespace

bool text_label_install_refresh() noexcept
{
    if (!core::image_matches(kRefreshRva, kRefreshBytes) ||
        !core::image_matches(kSetHashRva, kSetHashBytes) ||
        !core::image_matches(kStoreRva, kStoreBytes) ||
        !core::image_matches(kInvalidateRva, kInvalidateBytes) ||
        !core::image_matches(kAnnounceRva, kAnnounceBytes)) {
        PSP_WARN("camera label: text widget refresh does not match this build; label shows its first words");
        return false;
    }
    const core::Image& img = core::image();
    g_refresh = reinterpret_cast<RefreshFn>(img.at(kRefreshRva));
    g_set_hash = reinterpret_cast<SetHashFn>(img.at(kSetHashRva));
    g_invalidate = reinterpret_cast<InvalidateFn>(img.at(kInvalidateRva));
    g_announce = reinterpret_cast<AnnounceFn>(img.at(kAnnounceRva));
    g_text_vtable = img.at(kTextVtable);
    // The predicate first: without it a refresh would show the cached words again.
    if (!core::hook("text resolve predicate", kPredRva, &pred_detour, &g_pred_orig, kPredBytes))
        return false;
    // Then the store, which is how the widget is found when the screen is built.
    if (!core::hook("text label store", kStoreRva, &store_detour, &g_store_orig, kStoreBytes))
        PSP_WARN("camera label: label store hook not placed; the widget is only found by the poll");
    return core::hook("text widget poll", kPollRva, &poll_detour, &g_poll_orig, kPollBytes);
}

void text_label_camera_frame() noexcept
{
    g_camera_seen_ms.store(GetTickCount64(), std::memory_order_relaxed);
    // The text widgets' own poll is event-driven (it runs at load and on UI changes, not
    // per frame), so a changed label would otherwise only reach the screen when something
    // else happens to touch the widget. This runs on every photo mode camera frame, and
    // does nothing unless the words changed since the last refresh.
    maybe_refresh(g_widget.load(std::memory_order_relaxed));
}

void text_label_report() noexcept
{
    static uint64_t last_polls = 0;
    const uint64_t polls = g_polls.load(std::memory_order_relaxed);
    if (polls == last_polls)
        return;
    PSP_INFO("camera label: widget polled %llu times, refreshed %llu times",
             static_cast<unsigned long long>(polls),
             static_cast<unsigned long long>(g_rebinds.load(std::memory_order_relaxed)));
    last_polls = polls;
}

uintptr_t text_label_widget() noexcept { return g_widget.load(std::memory_order_relaxed); }

namespace {

constexpr uint32_t kOffVisible = 0x155; // u8, on every widget
std::atomic<bool> g_ui_seen{false};

PhotoUi read_photo_ui() noexcept
{
    uintptr_t w = text_label_widget();
    if (!w || core::read<uintptr_t>(w).value_or(0) != g_text_vtable)
        return PhotoUi::Unknown;
    for (int depth = 0; depth < 32; ++depth) {
        const auto visible = core::read<uint8_t>(w + kOffVisible);
        const auto parent = core::read<uintptr_t>(w + kOffParent);
        if (!visible || !parent || (!*parent && depth == 0)) // not on any screen
            return PhotoUi::Unknown;
        if (!*visible)
            return PhotoUi::Hidden;
        if (!*parent)
            return PhotoUi::Shown;
        w = *parent;
    }
    return PhotoUi::Unknown;
}

} // namespace

PhotoUi photo_ui_state() noexcept
{
    return g_ui_seen.load(std::memory_order_relaxed) ? read_photo_ui() : PhotoUi::Unknown;
}

void photo_ui_watch(bool fresh, bool shooting) noexcept
{
    if (fresh)
        g_ui_seen.store(false, std::memory_order_relaxed);
    if (shooting || g_ui_seen.load(std::memory_order_relaxed) || read_photo_ui() != PhotoUi::Shown)
        return;
    g_ui_seen.store(true, std::memory_order_relaxed);
    PSP_INFO("photo screen: its visibility can be read");
}

// The game's own "resolve this widget's key again and redraw it" path, the same steps the
// label takes when its words change: bind the hash with notify, refresh, mark dirty if the
// refresh reported no layout change, then announce the Text property.
bool text_widget_reload(void* w) noexcept
{
    if (!w || !g_refresh || !g_set_hash || !g_invalidate || !g_announce)
        return false;
    const auto p = reinterpret_cast<uintptr_t>(w);
    __try {
        if (*reinterpret_cast<const uintptr_t*>(p) != g_text_vtable ||
            *reinterpret_cast<const void* const*>(p + kOffParent) == nullptr)
            return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return refresh(p);
}

} // namespace game
