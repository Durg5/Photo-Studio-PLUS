#include "game/unlock.hpp"

#include "core/hooks.hpp"
#include "core/image.hpp"
#include "core/log.hpp"
#include "core/memory.hpp"
#include "game/resolve.hpp"
#include "game/sites.hpp"

#include <atomic>
#include <cstdint>
#include <iterator>
#include <optional>

namespace game {

namespace {

namespace site = sites::unlock;

// The block is a context the game turns on and off, and the photo mode script listens to it
// through callbacks kept in a table by context id. The plugin keeps those callbacks under an
// id nothing ever turns on: same table slot (only the lowest bits pick it), top bit flipped.
// The script then never hears of a block, and flipping the bit back undoes it all.
constexpr uint32_t kParkedBit = 0x8000'0000;
constexpr uint32_t kContexts[] = {site::kContextBlocked, site::kContextRestricted};

constexpr uint32_t parked(uint32_t id) noexcept
{
    for (const uint32_t c : kContexts)
        if (id == c)
            return id ^ kParkedBit;
    return id;
}

using MenuEntryFn = uint64_t(uint8_t* provider, uint8_t available);
using RegisterFn = uint64_t(uint32_t context, uint64_t on_clear, uint64_t on_set);
using DeleteFn = uint64_t(uint32_t context);
using RestrictFn = uint64_t(uint8_t* director, uint8_t on);
using ChooseFn = uint64_t(uint8_t* state);
MenuEntryFn* g_menu_entry_orig = nullptr;
RegisterFn* g_register_orig = nullptr;
DeleteFn* g_delete_orig = nullptr;
RestrictFn* g_restrict_orig = nullptr;
ChooseFn* g_choose_orig = nullptr;

bool g_parking = false;            // both table hooks are in place
bool g_parked[std::size(kContexts)] = {};
std::atomic<uint32_t> g_opened{0}; // times the menu entry was turned back on

// The story is running: not the main menu, not another mode.
bool in_story() noexcept
{
    const auto holder = core::read<uintptr_t>(resolved().mission_state);
    if (!holder || !*holder)
        return false;
    const auto mode = core::read<uint32_t>(*holder + site::kModeScript);
    return mode && *mode == site::kStoryScript;
}

// How many holders keep photo mode shut, or nothing when it cannot be read.
std::optional<uint32_t> lock_count() noexcept
{
    const auto registry = core::read<uintptr_t>(resolved().feature_locks);
    if (!registry || !*registry)
        return std::nullopt;
    const auto list = core::read<uintptr_t>(*registry + site::kLockList);
    const auto count = core::read<uint16_t>(*registry + site::kLockCount);
    if (!list || !*list || !count)
        return std::nullopt;
    for (uint32_t i = 0; i < *count; ++i) {
        const auto entry = core::read<uint64_t>(*list + i * sizeof(uint64_t));
        if (!entry)
            return std::nullopt;
        if (static_cast<uint32_t>(*entry) == site::kPhotoModeLock)
            return static_cast<uint32_t>(*entry >> 32);
    }
    return std::nullopt;
}

// Address of `id` in one of the game's context tables (0 = not there). Groups of 16 slots:
// 16 control bytes (top bit set = empty), then 16 entries that start with the id.
uintptr_t find_context(uintptr_t groups_at, uintptr_t table_at, uint32_t stride,
                       uint32_t id) noexcept
{
    if (!groups_at || !table_at)
        return 0;
    const auto groups = core::read<uint32_t>(groups_at);
    const auto table = core::read<uintptr_t>(table_at);
    if (!groups || !table || !*table || *groups > site::kMaxGroups)
        return 0;
    for (uint32_t g = 0; g < *groups; ++g) {
        const uintptr_t group = *table + uintptr_t{g} * (16 + 16 * stride);
        uint8_t control[16];
        if (!core::guarded_copy(control, group, sizeof control))
            return 0;
        for (uint32_t i = 0; i < 16; ++i) {
            if (control[i] != (id & 0x7F))
                continue;
            const uintptr_t at = group + 16 + uintptr_t{i} * stride;
            if (const auto key = core::read<uint32_t>(at); key && *key == id)
                return at;
        }
    }
    return 0;
}

uintptr_t find_callbacks(uint32_t id) noexcept
{
    return find_context(resolved().context_calls_groups, resolved().context_calls,
                        site::kCallsStride, id);
}

bool context_on(uint32_t id) noexcept
{
    return find_context(resolved().context_on_groups, resolved().context_on, site::kOnStride,
                        id) != 0;
}

uint32_t cutscene() noexcept
{
    const auto id = resolved().cutscene ? core::read<uint32_t>(resolved().cutscene) : std::nullopt;
    return id.value_or(0);
}

uint64_t menu_entry_detour(uint8_t* provider, uint8_t available)
{
    if (!available && in_story()) {
        available = 1;
        if (g_opened.fetch_add(1, std::memory_order_relaxed) < 20)
            PSP_INFO("unlock: the pause menu had photo mode switched off; switched on");
    }
    return g_menu_entry_orig(provider, available);
}

uint64_t register_detour(uint32_t context, uint64_t on_clear, uint64_t on_set)
{
    return g_register_orig(parked(context), on_clear, on_set);
}

uint64_t delete_detour(uint32_t context) { return g_delete_orig(parked(context)); }

uint64_t restrict_detour(uint8_t* director, uint8_t on)
{
    if (on) {
        PSP_INFO("unlock: the game asked for a restricted photo camera; left unrestricted");
        return 0;
    }
    return g_restrict_orig(director, on);
}

uint64_t choose_detour(uint8_t* state)
{
    const uint64_t result = g_choose_orig(state);
    const auto request = core::read<uint8_t>(resolved().photo_request);
    if (!request || (*request & (site::kRequestFull | site::kRequestPhone)) != site::kRequestFull)
        return result;
    const uint8_t flags = state[site::kStateFlags];
    uint8_t& choice = state[site::kChoiceFlags];
    if (!(flags & site::kStateActive))
        return result;
    const bool opening = !(flags & site::kStateWasActive);

    // Aperture, focus and the other lens rows: locked when the view came from a scene's own
    // camera. The script looks once, as photo mode opens.
    uint8_t& lens = state[site::kLensFlags];
    if (lens & site::kLensSceneView) {
        if (opening)
            PSP_INFO("unlock: the game locked the lens rows (lens %02X); unlocked", lens);
        lens = static_cast<uint8_t>(lens & ~site::kLensSceneView);
        if (!(lens & site::kLensLocked) &&
            *reinterpret_cast<int32_t*>(state + site::kLensRestrictCount) <= 0)
            choice |= site::kChoiceLens;
    }

    if (!(choice & site::kChoiceFixed))
        return result;
    // The camera is made on the first frame; after that the bits only have to agree with it.
    // A fixed one from before the plugin loaded stays as it is until photo mode closes.
    if (const auto camera = core::read<uintptr_t>(reinterpret_cast<uintptr_t>(state) + site::kCamera);
        camera && *camera) {
        const auto kind = core::read<uintptr_t>(*camera);
        if (!kind || *kind != core::image().at(sites::kCamVtable))
            return result;
    }
    if (opening)
        PSP_INFO("unlock: the game chose the fixed photo camera (state %02X, choice %02X, "
                 "restrictions %u); giving the free one",
                 flags, choice, *reinterpret_cast<uint32_t*>(state + site::kRestrictCount));
    choice = static_cast<uint8_t>((choice & ~site::kChoiceFixed) | site::kChoiceFree);
    return result;
}

} // namespace

bool unlock_install() noexcept
{
    const Resolved& r = resolved();
    bool ok = r.mission_state &&
              core::hook("pause menu photo entry", site::kMenuEntryRva, &menu_entry_detour,
                         &g_menu_entry_orig, site::kMenuEntryBytes);
    // Parking needs both: callbacks put away under another id must also be found there when
    // the script removes them.
    g_parking = core::hook("context callbacks removal", site::kDeleteRva, &delete_detour,
                           &g_delete_orig, site::kDeleteBytes) &&
                core::hook("context callbacks", site::kRegisterRva, &register_detour,
                           &g_register_orig, site::kRegisterBytes);
    ok &= g_parking;
    ok &= core::hook("photo camera restriction", site::kRestrictRva, &restrict_detour,
                     &g_restrict_orig, site::kRestrictBytes);
    ok &= r.photo_request && core::hook("photo camera choice", site::kChooseRva, &choose_detour,
                                        &g_choose_orig, site::kChooseBytes);
    return ok;
}

void unlock_tick() noexcept
{
    if (!g_parking)
        return;

    // Callbacks from before the plugin loaded. If photo mode is blocked right now the script
    // has already heard so, and must also hear the end of it: wait for that first.
    const auto locks = lock_count();
    for (size_t i = 0; i < std::size(kContexts); ++i) {
        if (g_parked[i])
            continue;
        if (find_callbacks(parked(kContexts[i]))) {
            g_parked[i] = true;
            PSP_INFO("unlock: photo mode script no longer hears context %08X", kContexts[i]);
            continue;
        }
        const uintptr_t at = find_callbacks(kContexts[i]);
        if (!at || !locks)
            continue;
        if (*locks != 0) {
            static bool said = false;
            if (!said)
                PSP_WARN("unlock: photo mode is already blocked by the scene that is running; "
                         "it opens again once that scene ends, and stays open after that");
            said = true;
            continue;
        }
        const uint32_t id = parked(kContexts[i]);
        (void)core::guarded_store(at, &id, sizeof id);
    }

    static bool last_blocked = false;
    static uint32_t last_scene = 0;
    const bool blocked = context_on(site::kContextBlocked);
    const uint32_t scene = cutscene();
    if (blocked != last_blocked || scene != last_scene) {
        last_blocked = blocked;
        last_scene = scene;
        unlock_report("unlock");
    }
}

void unlock_report(const char* tag) noexcept
{
    const auto locks = lock_count();
    PSP_INFO("%s: game wants photo mode %s, camera %s, locks held %d, cutscene %08X", tag,
             context_on(site::kContextBlocked) ? "blocked" : "allowed",
             context_on(site::kContextRestricted) ? "restricted" : "free",
             locks ? static_cast<int>(*locks) : -1, cutscene());
}

void unlock_uninstall() noexcept
{
    if (!g_parking)
        return;
    for (const uint32_t id : kContexts)
        if (const uintptr_t at = find_callbacks(parked(id)))
            (void)core::guarded_store(at, &id, sizeof id);
    g_parking = false;
}

} // namespace game
