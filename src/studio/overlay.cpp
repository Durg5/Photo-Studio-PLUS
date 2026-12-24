#include "studio/overlay.hpp"

#include "capture/grab.hpp"
#include "core/log.hpp"
#include "core/settings.hpp"
#include "game/photo_mode.hpp"
#include "input/game_pad.hpp"
#include "input/mouse_hold.hpp"
#include "input/pad_mask.hpp"
#include "studio/overlay_core.hpp"
#include "studio/overlay_draw.hpp"

#include <windows.h>

#include <atomic>

namespace studio {
namespace {

const vise::Host* g_host = nullptr;
vise_handle_t g_hud{}, g_keys{};
bool g_hud_on = false, g_keys_on = false;

std::atomic<uint64_t> g_presents{0}, g_present_ms{0};
std::atomic<uint64_t> g_key_ms{0}; // when the key was pressed; 0 = handled
std::atomic<bool> g_open{false}, g_by_key{false};
std::atomic<int> g_row{0};
int g_at_start[core::kSettingCount] = {};
std::atomic<int> g_opened[core::kSettingCount] = {};
OverlayNav g_nav; // camera thread

constexpr uint64_t kKeyFreshMs = 500; // a press outside photo mode is not kept for later

// Render thread, every presented frame.
void VISE_CALL hud(void*, const vise_draw_api_v1* draw)
{
    g_presents.fetch_add(1, std::memory_order_release);
    g_present_ms.store(GetTickCount64(), std::memory_order_relaxed);
    if (!draw || !g_open.load(std::memory_order_relaxed) || capture::grab_shooting() ||
        !game::photo_camera_live())
        return;
    try {
        OverlayView v;
        v.row = g_row.load(std::memory_order_relaxed);
        v.keyboard = g_by_key.load(std::memory_order_relaxed);
        for (size_t i = 0; i < core::kSettingCount; ++i) {
            v.values[i] = core::setting(static_cast<core::Setting>(i));
            v.at_start[i] = g_at_start[i];
            v.opened[i] = g_opened[i].load(std::memory_order_relaxed);
        }
        static core::Look s_own[core::kOwnLooks]; // render thread only
        for (int i = 0; i < core::kOwnLooks; ++i) {
            (void)core::own_look(i, s_own[i]);
            v.own[i] = s_own[i];
        }
        OverlayPainter(*draw).draw(v);
    } catch (...) {
    }
}

// Game window thread.
void VISE_CALL key(void*, uint32_t vk, int32_t down, uint32_t mods)
{
    if (down && !(mods & VISE_KEY_MOD_REPEAT) && vk != 0 &&
        static_cast<int>(vk) == core::setting(core::Setting::OverlayKey))
        g_key_ms.store(GetTickCount64(), std::memory_order_release);
}

void change(const core::SettingSpec& s, int value) noexcept
{
    const int before = core::setting(s.id);
    if (value == before)
        return;
    core::setting_set(s.id, value);
    PSP_INFO("overlay: %s %d -> %d (%s)", s.key, before, value, core::applies_words(s.applies));
}

} // namespace

void overlay_start(const vise::Host& host) noexcept
{
    g_host = &host;
    for (size_t i = 0; i < core::kSettingCount; ++i)
        g_at_start[i] = core::setting(static_cast<core::Setting>(i));
    g_hud_on = host.register_hud(&hud, nullptr, &g_hud) == VISE_OK;
    g_keys_on = host.register_key(&key, nullptr, &g_keys) == VISE_OK;
    if (!g_hud_on)
        PSP_WARN("overlay: the host has no overlay drawing; settings are changed in the file only");
    else if (!g_keys_on)
        PSP_WARN("overlay: the host reports no keys; open it with R3 + View");
}

void overlay_stop() noexcept
{
    if (!g_host)
        return;
    g_open.store(false, std::memory_order_relaxed);
    input::mouse_hold_stop();
    if (g_hud_on)
        (void)g_host->unregister_hud(g_hud);
    if (g_keys_on)
        (void)g_host->unregister_key(g_keys);
    g_hud_on = g_keys_on = false;
    g_host = nullptr;
}

uint32_t overlay_camera_frame(input::Pad& pad, bool fresh) noexcept
{
    namespace b = input::button;
    bool open = g_open.load(std::memory_order_relaxed);
    if (fresh) {
        open = false;
        for (size_t i = 0; i < core::kSettingCount; ++i)
            g_opened[i].store(core::setting(static_cast<core::Setting>(i)), std::memory_order_relaxed);
    }
    const uint64_t now = GetTickCount64();
    const uint64_t key_at = g_key_ms.exchange(0, std::memory_order_acquire);
    const bool by_key = key_at != 0 && now - key_at < kKeyFreshMs;
    const bool shooting = capture::grab_shooting();
    const bool by_pad = (pad.held & b::kR3) && (pad.pressed & b::kBack);

    if (g_hud_on && !shooting) {
        if (by_key || by_pad) {
            open = !open;
            if (open) {
                g_by_key.store(by_key, std::memory_order_relaxed);
                g_nav.open(pad);
            }
            PSP_INFO("overlay: %s", open ? "opened" : "closed");
        } else if (open) {
            const OverlayNav::Act act = g_nav.frame(pad, now);
            const core::SettingSpec& s = core::kSettings[static_cast<size_t>(g_nav.row())];
            g_row.store(g_nav.row(), std::memory_order_relaxed);
            if (act.reset)
                change(s, s.def);
            else if (act.change)
                change(s, core::setting_step(s, core::setting(s.id), act.change));
            if (act.close) {
                open = false;
                PSP_INFO("overlay: closed");
            }
        }
    }
    const bool was = g_open.exchange(open, std::memory_order_relaxed);
    input::game_pad_overlay(open);
    input::mouse_hold_frame(open);
    if (by_pad) // also when it just closed: this press was not the menu's
        pad.pressed = static_cast<uint16_t>(pad.pressed & ~b::kBack);
    if (!open && !was)
        return 0;
    // The overlay holds everything: the Studio camera and the rows get a controller at rest.
    const bool connected = pad.connected;
    pad = {};
    pad.connected = connected;
    return input::kHideAll;
}

uint64_t overlay_presents() noexcept { return g_presents.load(std::memory_order_acquire); }

bool overlay_counts_presents() noexcept
{
    return GetTickCount64() - g_present_ms.load(std::memory_order_relaxed) < 250;
}

} // namespace studio
