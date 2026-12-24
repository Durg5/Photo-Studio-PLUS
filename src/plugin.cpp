// Photo Studio PLUS - VISE plugin entry point.
//
// Load order: ABI check -> capabilities -> image identity gate -> site checks
// -> hooks. Everything that calls natives runs on the one studio script fiber.

#include <vise.hpp>

#include <studio/version.hpp>

#include "capture/grab.hpp"
#include "capture/shutter.hpp"
#include "core/hooks.hpp"
#include "core/image.hpp"
#include "core/log.hpp"
#include "core/restore.hpp"
#include "core/settings.hpp"
#include "core/trace.hpp"
#include "game/camera.hpp"
#include "game/photo_mode.hpp"
#include "game/exposure.hpp"
#include "game/fade.hpp"
#include "game/lens_range.hpp"
#include "game/look.hpp"
#include "game/notice.hpp"
#include "game/ped_probe.hpp"
#include "game/pools.hpp"
#include "game/follow.hpp"
#include "game/timeflow.hpp"
#include "game/upscaler.hpp"
#include "game/resolve.hpp"
#include "game/sites.hpp"
#include "game/tele_stream.hpp"
#include "game/text_label.hpp"
#include "game/unlock.hpp"
#include "input/game_pad.hpp"
#include "input/pad_mask.hpp"
#include "studio/menu.hpp"
#include "studio/overlay.hpp"

#include <atomic>

namespace {

vise::Host g_host(nullptr);
vise_handle_t g_fiber{};
std::atomic<bool> g_stop{false};
bool g_game_ready = false; // image matched, identity verified, sites checked

void report_capabilities(const vise::Host& api) noexcept
{
    constexpr const char* names[] = {"script_tick", "fibers",     "natives", "target_image",
                                     "events",      "pause_menu", "hooks",   "keyboard",
                                     "overlay_draw", "log_read"};
    for (const char* name : names)
        PSP_INFO("capability %-12s : %s", name, api.has_capability(name) ? "yes" : "no");
}

// Binds the game image if it is matched and is the supported build. Idempotent.
bool bind_game(const vise::Host& api) noexcept
{
    if (g_game_ready)
        return true;
    core::Image img;
    if (!core::image_query(api, img))
        return false;
    PSP_INFO("target image: base=0x%llX size=0x%llX stamp=0x%08X",
             static_cast<unsigned long long>(img.base), static_cast<unsigned long long>(img.size),
             img.stamp);
    if (img.size != game::sites::kImageSize || img.stamp != game::sites::kImageStamp) {
        PSP_ERROR("unsupported game build; Photo Studio PLUS stays idle");
        g_stop.store(true, std::memory_order_release);
        return false;
    }
    core::image_bind(img);

    game::Resolved r;
    game::resolve_all(r);
    game::text_label_init();
    if (api.has_hooks()) {
        if (!game::photo_mode_install())
            PSP_WARN("photo mode detection unavailable (camera hook not placed)");
        if (!game::unlock_install())
            PSP_WARN("not every photo mode lock could be lifted; it may stay unavailable in cutscenes");
        if (!game::text_label_install_refresh())
            PSP_WARN("camera label: refresh hook not placed; the label shows its first words only");
        game::camera_noclip(true);
        if (!game::fade_install())
            PSP_WARN("close-up fade hook not placed; people still fade near the camera");
        if (!game::exposure_install())
            PSP_WARN("exposure hook not placed; the game keeps adapting the brightness in photo mode");
        if (!game::look_install())
            PSP_WARN("look hook not placed; the Look setting does nothing");
        game::pools_install();
        if (!game::tele_stream_install())
            PSP_WARN("streaming hook not placed; long lenses can fill the video memory");
        if (!input::game_pad_install())
            PSP_WARN("game input not readable; only Xbox-type controllers reach the Studio");
        game::lens_range_install();
        if (!input::pad_mask_install())
            PSP_WARN("pad hook not placed; photo mode's menu also sees the Studio camera's buttons");
        if (!game::timeflow_install())
            PSP_WARN("time hook not placed; long exposure unavailable");
        if (!game::upscaler_install())
            PSP_WARN("upscaler hook not placed; super resolution joins frames that share history");
        if (capture::shutter_install())
            capture::grab_start();
        else
            PSP_WARN("shutter hook not placed; photos are not saved");
        // Observation only: names photo mode's list so the Studio's rows have a place to go.
        (void)studio::menu_install();
    } else {
        PSP_WARN("host has no hook support; photo mode detection unavailable");
    }
    g_game_ready = true;
    return true;
}

// The studio's single script fiber.
void VISE_CALL studio_fiber(void*)
{
    while (!g_stop.load(std::memory_order_acquire)) {
        // During a long exposure the fiber gets to run inside the world updates the plugin
        // lets through; it stays out of them entirely (nothing it does is needed then).
        if (game::timeflow_released()) {
            if (g_host.script_wait(0) != VISE_OK)
                break;
            continue;
        }
        if (g_game_ready || bind_game(g_host)) {
            game::photo_mode_tick(g_host);
            game::unlock_tick();
            game::ped_probe_tick(g_host);
            game::follow_tick(g_host);
            game::text_label_tick();
            game::lens_range_tick();
            game::notice_tick(g_host);
            studio::menu_tick();
        }
        if (g_host.script_wait(0) != VISE_OK)
            break;
    }
}

} // namespace

VISE_PLUGIN_ENTRY(const vise_host_api_v1* host, vise_plugin_info_v1* info)
{
    const vise::Host api(host);
    if (const auto st = api.check(); st != VISE_OK)
        return st;
    if (g_host)
        return VISE_ERR_ALREADY_REGISTERED;
    if (const auto st = vise::fill_info(info, studio::kName, studio::kVersion, studio::kAuthor);
        st != VISE_OK)
        return st;

    g_host = api;
    core::log_bind(&g_host);
    core::hooks_bind(&g_host);
    PSP_INFO("%s %s loading", studio::kName, studio::kVersion);
    report_capabilities(api);

    // Natives are checked where they are used: a host may bring them up after init.
    if (!api.has_fibers()) {
        PSP_ERROR("host lacks script fibers; plugin stays idle");
        core::log_bind(nullptr);
        core::hooks_bind(nullptr);
        g_host = vise::Host(nullptr);
        return VISE_ERR_NOT_SUPPORTED;
    }

    core::settings_start(studio::kVersion);
    studio::overlay_start(g_host);

    // Hooks are cheapest to place now; if the image is not matched yet the fiber retries.
    g_stop.store(false, std::memory_order_release);
    bind_game(api);

    if (const auto st = api.register_script(&studio_fiber, nullptr, &g_fiber); st != VISE_OK) {
        PSP_ERROR("register_script failed (%d)", static_cast<int>(st));
        core::hooks_remove_all();
        studio::overlay_stop();
        core::settings_stop();
        core::trace_stop();
        core::log_bind(nullptr);
        core::hooks_bind(nullptr);
        g_host = vise::Host(nullptr);
        return st;
    }
    return VISE_OK;
}

VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1* host)
{
    if (g_host.get() != host)
        return;
    g_stop.store(true, std::memory_order_release);
    (void)g_host.unregister_script(g_fiber);
    studio::overlay_stop();
    // Only thread-agnostic undos (byte patches) are safe here; native undos run
    // on the fiber when photo mode closes.
    core::ledger_restore_all();
    game::upscaler_uninstall();
    game::timeflow_uninstall();
    game::tele_stream_uninstall();
    game::unlock_uninstall();
    game::camera_noclip(false);
    // VISE removes a plugin's hooks itself before calling shutdown.
    capture::grab_stop();
    core::settings_stop();
    PSP_INFO("%s shut down", studio::kName);
    core::trace_stop();
    core::log_bind(nullptr);
    core::hooks_bind(nullptr);
    g_host = vise::Host(nullptr);
}
