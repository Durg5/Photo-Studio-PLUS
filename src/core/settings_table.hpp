#pragma once

// Every setting: where it is kept in PhotoStudioPlus.ini, its limits, the steps the settings
// overlay moves it by, its words, and when a change takes effect. No system dependency.

#include "core/ini_text.hpp"
#include "core/looks.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>

namespace core {

enum class Setting : uint8_t {
    Format, Exposure, SuperRes, Follow, MotionBlur, HoldExposure, HdrPhotos,
    Look, LookStrength,
    ExposureFps, ExposureFpsVehicle, RealTime, Preroll, FreezeAllHair, FreezePlayerHair, FreezePose,
    VehicleHairSync, HoldControls, HairStep,
    Sharpen, FreshFrames, NativeScale, TeleLimit,
    FocusMax, ApertureMin, DriveSource,
    WorldPool, DebugLog, SuperDebug, OverlayKey, HideNotice,
    Count
};
inline constexpr size_t kSettingCount = static_cast<size_t>(Setting::Count);

enum class Applies : uint8_t { Now, NextPhoto, NextOpen, Restart };
enum class Shown : uint8_t { OnOff, Number, Format, Shutter, Times, MotionBlur, Percent, PerSecond,
                             Millis, Metres, FNumber, Pool, Key, Look };
enum class Page : uint8_t { Photo, LongExposure, Detail, Camera, System, Count };
inline constexpr size_t kPageCount = static_cast<size_t>(Page::Count);
inline constexpr const char* kPageNames[kPageCount] = {"Photo", "Long exposure", "Detail", "Camera",
                                                       "System"};

struct SettingSpec {
    Setting id;
    Page page;
    const char* section;
    const char* key;
    int def, min, max;
    std::span<const int> steps; // what left/right goes through, lowest first
    Applies applies;
    Shown shown;
    const char* label;
    const char* help;
};

namespace steps {
inline constexpr int kOnOff[] = {0, 1};
inline constexpr int kFormats[] = {0, 1, 2, 3, 4};
inline constexpr int kShutter[] = {0,     125,    250,    500,    1000,    2000,    4000,    8000,   16667,
                                   33333, 66667,  125000, 250000, 500000,  1000000, 2000000, 4000000, 8000000};
inline constexpr int kSuper[] = {1, 2, 3, 4};
inline constexpr int kBlur[] = {-1, 0, 25, 50, 75, 100};
inline constexpr int kLook[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
static_assert(std::size(kLook) == kLookCount);
inline constexpr int kStrength[] = {10, 20, 30, 40, 50, 60, 70, 80, 90, 100};
inline constexpr int kFps[] = {30, 60, 90, 120, 180, 240, 300, 360, 420, 480};
inline constexpr int kPreroll[] = {0, 100, 200, 300, 400, 500, 750, 1000, 1500, 2000};
inline constexpr int kSharpen[] = {0, 20, 40, 60, 80, 100, 125, 150, 175, 200};
inline constexpr int kTele[] = {0, 2, 3, 4, 5, 6, 7, 8, 10, 12, 15, 20, 25, 30};
inline constexpr int kFocus[] = {0, 50, 100, 200, 300, 500, 1000, 2000, 5000};
inline constexpr int kAperture[] = {0, 5, 7, 10, 12, 14, 18, 20, 28};
inline constexpr int kPool[] = {0, 100, 125, 150, 175, 200, 250};
inline constexpr int kKeys[] = {0x00, 0x13, 0x22, 0x24, 0x71, 0x72, 0x73}; // off, Pause, PgDn, Home, F2-F4
} // namespace steps

// Rows appear in this order; it must also be the order of the enum.
inline constexpr SettingSpec kSettings[kSettingCount] = {
    {Setting::Format, Page::Photo, "photo", "format", 0, 0, 4, steps::kFormats, Applies::NextPhoto,
     Shown::Format, "Save As", "File type of your photos. RAW keeps the full light range for editing."},
    {Setting::Exposure, Page::Photo, "photo", "exposure_us", 0, 0, 60000000, steps::kShutter,
     Applies::NextPhoto, Shown::Shutter, "Exposure",
     "Shutter time. Slow shutters let moving things blur along their path."},
    {Setting::SuperRes, Page::Photo, "photo", "super_resolution", 1, 1, 4, steps::kSuper,
     Applies::NextPhoto, Shown::Times, "Super Resolution",
     "Photos larger than the screen. Larger sizes take longer."},
    {Setting::Follow, Page::Photo, "photo", "follow_player", 1, 0, 1, steps::kOnOff,
     Applies::NextPhoto, Shown::OnOff, "Follow Player",
     "In a long exposure the camera rides with you: you stay sharp, the world blurs."},
    {Setting::MotionBlur, Page::Photo, "photo", "motion_blur", -1, -1, 100, steps::kBlur,
     Applies::Now, Shown::MotionBlur, "Motion Blur in Shots",
     "The game's own motion blur in single photos."},
    {Setting::HoldExposure, Page::Photo, "photo", "hold_exposure", 1, 0, 1, steps::kOnOff,
     Applies::Now, Shown::OnOff, "Hold Exposure",
     "Stops the game from brightening or darkening the scene by itself in photo mode."},
    {Setting::HdrPhotos, Page::Photo, "photo", "hdr_photos", 1, 0, 1, steps::kOnOff,
     Applies::NextPhoto, Shown::OnOff, "HDR Photos",
     "While the game runs in HDR, an HDR copy (.jxr) is saved beside each PNG or JPG."},
    {Setting::Look, Page::Photo, "photo", "look", 0, 0, kLookCount - 1, steps::kLook, Applies::Now,
     Shown::Look, "Look",
     "Film-style colours, seen live and in your photos. Make your own in PhotoStudioPlus-looks.ini."},
    {Setting::LookStrength, Page::Photo, "photo", "look_strength", 100, 10, 100, steps::kStrength,
     Applies::Now, Shown::Percent, "Look Strength", "How strongly the look colours the picture."},

    {Setting::ExposureFps, Page::LongExposure, "photo", "exposure_fps", 240, 30, 480, steps::kFps,
     Applies::NextPhoto, Shown::PerSecond, "Smoothness",
     "Frames per second of exposure. Higher gives smoother light trails and a longer wait."},
    {Setting::ExposureFpsVehicle, Page::LongExposure, "photo", "exposure_fps_vehicle", 120, 30, 480,
     steps::kFps, Applies::NextPhoto, Shown::PerSecond, "Smoothness in a Vehicle",
     "The same while you are in a vehicle. The lower of the two is used."},
    {Setting::RealTime, Page::LongExposure, "photo", "vehicle_real_time", 0, 0, 1, steps::kOnOff,
     Applies::NextPhoto, Shown::OnOff, "Real Time in a Vehicle",
     "The game runs at normal speed for exposures from 1/8 s. Natural hair, fewer frames."},
    {Setting::Preroll, Page::LongExposure, "photo", "exposure_preroll_ms", 0, 0, 2000,
     steps::kPreroll, Applies::NextPhoto, Shown::Millis, "Settle Time",
     "Lets hair settle before the photo. Not used with frozen hair, except in real time."},
    {Setting::FreezeAllHair, Page::LongExposure, "photo", "freeze_all_hair", 1, 0, 1, steps::kOnOff,
     Applies::NextPhoto, Shown::OnOff, "Freeze Hair and Cloth",
     "Holds everyone's hair and cloth still during the exposure."},
    {Setting::FreezePlayerHair, Page::LongExposure, "photo", "freeze_player_hair", 1, 0, 1,
     steps::kOnOff, Applies::NextPhoto, Shown::OnOff, "Freeze My Hair",
     "The same for your character only. Matters when the row above is off."},
    {Setting::FreezePose, Page::LongExposure, "photo", "freeze_player_pose", 1, 0, 1, steps::kOnOff,
     Applies::NextPhoto, Shown::OnOff, "Freeze My Pose",
     "Keeps your character's body still during the exposure."},
    {Setting::VehicleHairSync, Page::LongExposure, "photo", "vehicle_hair_sync", 1, 0, 1,
     steps::kOnOff, Applies::NextPhoto, Shown::OnOff, "Hair Follows the Head",
     "On: hair moves with the character in a long exposure. Off: it holds its shape."},
    {Setting::HoldControls, Page::LongExposure, "photo", "hold_vehicle_controls", 1, 0, 1,
     steps::kOnOff, Applies::NextPhoto, Shown::OnOff, "Hold Vehicle Controls",
     "Keeps steering, throttle and gear as they were while the exposure runs."},
    {Setting::HairStep, Page::LongExposure, "photo", "hair_dt", 0, 0, 1, steps::kOnOff,
     Applies::NextPhoto, Shown::OnOff, "Hair Follows World Time",
     "Experimental. Only matters when Freeze Hair and Cloth is off."},

    {Setting::Sharpen, Page::Detail, "photo", "sr_sharpen", 60, 0, 200, steps::kSharpen,
     Applies::NextPhoto, Shown::Percent, "Sharpening",
     "Sharpening of super resolution stills. Long exposures are not sharpened."},
    {Setting::FreshFrames, Page::Detail, "photo", "sr_fresh_frames", 0, 0, 1, steps::kOnOff,
     Applies::NextPhoto, Shown::OnOff, "Fresh Frames",
     "Super resolution without the upscaler's history: faster but softer."},
    {Setting::NativeScale, Page::Detail, "photo", "pin_native_scale", 1, 0, 1, steps::kOnOff,
     Applies::NextPhoto, Shown::OnOff, "Full Render Scale",
     "Renders photos at full size where the game would render smaller and enlarge."},
    {Setting::TeleLimit, Page::Detail, "streaming", "tele_zoom_limit", 6, 0, 30, steps::kTele,
     Applies::Now, Shown::Times, "Long Lens Detail",
     "How much detail a long lens may load. Higher is sharper and uses more video memory."},

    {Setting::FocusMax, Page::Camera, "studio", "focus_max_m", 1000, 0, 5000, steps::kFocus,
     Applies::NextOpen, Shown::Metres, "Farthest Focus",
     "Far end of the Focus Distance slider."},
    {Setting::ApertureMin, Page::Camera, "studio", "aperture_min_x10", 10, 0, 100, steps::kAperture,
     Applies::NextOpen, Shown::FNumber, "Widest Aperture",
     "Low end of the Aperture slider. Lower blurs the background more."},
    {Setting::DriveSource, Page::Camera, "studio", "drive_source", 1, 0, 1, steps::kOnOff,
     Applies::Now, Shown::OnOff, "Focus Follows Studio Camera",
     "Measures depth of field from the Studio camera instead of the game's."},

    {Setting::WorldPool, Page::System, "pools", "world_pool_percent", 0, 0, 500, steps::kPool,
     Applies::Restart, Shown::Pool, "World Memory",
     "Room the game sets aside for the world at startup. Automatic suits most setups."},
    {Setting::DebugLog, Page::System, "debug", "debug", 0, 0, 1, steps::kOnOff, Applies::Now,
     Shown::OnOff, "Detailed Log", "Writes more to vise.log, for finding bugs."},
    {Setting::SuperDebug, Page::System, "debug", "super_debug", 0, 0, 1, steps::kOnOff, Applies::Now,
     Shown::OnOff, "Super Debug",
     "Records everything about each photo in a Super debug folder beside your photos."},
    {Setting::OverlayKey, Page::System, "overlay", "key", 0x22, 0, 0xFE, steps::kKeys, Applies::Now,
     Shown::Key, "Menu Key", "Keyboard key that opens this menu. On a controller: hold R3 + View."},
    {Setting::HideNotice, Page::System, "overlay", "hide_vise_notice", 1, 0, 1, steps::kOnOff,
     Applies::Now, Shown::OnOff, "Hide VISE Notice",
     "Takes VISE's update notice off the screen 30 s after loading, so it stays out of photos."},
};

constexpr const SettingSpec& spec(Setting s) noexcept { return kSettings[static_cast<size_t>(s)]; }

constexpr bool settings_in_order() noexcept
{
    for (size_t i = 0; i < kSettingCount; ++i)
        if (static_cast<size_t>(kSettings[i].id) != i ||
            (i && kSettings[i].page < kSettings[i - 1].page))
            return false;
    return true;
}
static_assert(settings_in_order());

struct KeyName {
    int vk;
    const char* ini;
    const char* shown;
};
inline constexpr KeyName kKeyNames[] = {
    {0x00, "Off", "Off"},           {0x13, "Pause", "Pause"},   {0x21, "PageUp", "Page Up"},
    {0x22, "PageDown", "Page Down"}, {0x22, "PgDn", "Page Down"}, {0x23, "End", "End"},
    {0x24, "Home", "Home"},         {0x2D, "Insert", "Insert"}, {0x2E, "Delete", "Delete"},
    {0x70, "F1", "F1"}, {0x71, "F2", "F2"}, {0x72, "F3", "F3"},   {0x73, "F4", "F4"},
    {0x74, "F5", "F5"}, {0x75, "F6", "F6"}, {0x76, "F7", "F7"},   {0x77, "F8", "F8"},
    {0x78, "F9", "F9"}, {0x79, "F10", "F10"}, {0x7A, "F11", "F11"}, {0x7B, "F12", "F12"}};

// A value as found in the file. Out of range is brought to the nearest end; the few values
// whose old meaning differs are listed.
inline std::optional<int> setting_parse(const SettingSpec& s, std::string_view text)
{
    if (s.shown == Shown::Key)
        for (const KeyName& k : kKeyNames)
            if (ini_same(ini_trim(text), k.ini))
                return k.vk;
    const auto n = ini_number(text);
    if (!n)
        return std::nullopt;
    if (*n < s.min || *n > s.max) {
        // A format, super resolution or shutter time this version does not have: the default.
        if (s.shown == Shown::Format || s.id == Setting::SuperRes || s.shown == Shown::Shutter ||
            s.shown == Shown::Look)
            return s.def;
        // Any other number switches a switch on, as it always has.
        if (s.shown == Shown::OnOff)
            return 1;
    }
    return std::clamp(*n, s.min, s.max);
}

inline std::string setting_text(const SettingSpec& s, int value)
{
    if (s.shown == Shown::Key)
        for (const KeyName& k : kKeyNames)
            if (k.vk == value)
                return k.ini;
    return std::to_string(value);
}

// One step along the setting's list from any value. Switches go round, the rest stop at
// the ends.
inline int setting_step(const SettingSpec& s, int value, int dir) noexcept
{
    const auto& st = s.steps;
    const bool round = s.shown == Shown::OnOff || s.shown == Shown::Format || s.shown == Shown::Key ||
                       s.shown == Shown::Look;
    if (dir > 0) {
        for (const int v : st)
            if (v > value)
                return v;
        return round ? st.front() : std::max(value, st.back());
    }
    for (size_t i = st.size(); i-- > 0;)
        if (st[i] < value)
            return st[i];
    return round ? st.back() : std::min(value, st.front());
}

inline std::string setting_words(const SettingSpec& s, int v)
{
    char t[32] = {};
    const auto num = [&](const char* fmt) { std::snprintf(t, sizeof t, fmt, v); };
    switch (s.shown) {
    case Shown::OnOff: return v ? "On" : "Off";
    case Shown::Number: num("%d"); break;
    case Shown::Format: {
        constexpr const char* kNames[] = {"PNG", "JPG", "RAW + PNG", "RAW + JPG", "RAW"};
        return kNames[std::clamp(v, 0, 4)];
    }
    case Shown::Shutter:
        if (v <= 0)
            return "Off";
        if (v < 300000)
            std::snprintf(t, sizeof t, "1/%d s", (1000000 + v / 2) / v);
        else
            std::snprintf(t, sizeof t, "%.3g s", v / 1e6);
        break;
    case Shown::Times:
        if (s.id == Setting::SuperRes ? v <= 1 : v <= 0)
            return s.id == Setting::SuperRes ? "Off" : "No limit";
        num("%dx");
        break;
    case Shown::MotionBlur:
        if (v < 0)
            return "Game";
        if (v == 0)
            return "Off";
        num("%d%%");
        break;
    case Shown::Percent:
        if (v == 0)
            return "Off";
        num("%d%%");
        break;
    case Shown::PerSecond: num("%d fps"); break;
    case Shown::Millis:
        if (v == 0)
            return "Off";
        std::snprintf(t, sizeof t, "%.3g s", v / 1000.0);
        break;
    case Shown::Metres:
        if (v <= 20)
            return "Game (20 m)";
        num("%d m");
        break;
    case Shown::FNumber:
        if (v <= 0)
            return "Game";
        std::snprintf(t, sizeof t, "f/%.1f", std::clamp(v, 5, 100) / 10.0);
        break;
    case Shown::Pool:
        if (v == 0)
            return "Automatic";
        std::snprintf(t, sizeof t, "%d%%", std::max(v, 100));
        break;
    case Shown::Look: return look_name(v);
    case Shown::Key:
        for (const KeyName& k : kKeyNames)
            if (k.vk == v)
                return k.shown;
        num("Key %d");
        break;
    }
    return t;
}

constexpr const char* applies_words(Applies a) noexcept
{
    switch (a) {
    case Applies::Now: return "Changes right away";
    case Applies::NextPhoto: return "Used from the next photo";
    case Applies::NextOpen: return "Used the next time photo mode opens";
    case Applies::Restart: return "Needs a game restart";
    }
    return "";
}

// A setting as the file describes it: its help and its default, switched off by a leading ';'
// so later defaults still apply to what was never changed.
inline std::string setting_entry(const SettingSpec& s)
{
    std::string t = "; " + std::string(s.help);
    if (s.shown == Shown::OnOff)
        t += " (0 or 1";
    else if (s.shown == Shown::Key)
        t += " (a key name such as F4, or Off";
    else
        t += " (" + std::to_string(s.min) + " to " + std::to_string(s.max);
    t += s.applies == Applies::Restart ? "; needs a game restart)" : s.applies == Applies::NextOpen
             ? "; used the next time photo mode opens)" : ")";
    return t + "\r\n;" + std::string(s.key) + "=" + setting_text(s, s.def) + "\r\n";
}

inline constexpr const char* kVersionSection = "plugin";
inline constexpr const char* kVersionKey = "version";

inline std::string version_entry(std::string_view version)
{
    return "[" + std::string(kVersionSection) + "]\r\n"
           "; The version that last used this file. Updates keep your settings.\r\n" +
           std::string(kVersionKey) + "=" + std::string(version) + "\r\n";
}

// The file a first start leaves behind: the version, and every setting with its default.
inline std::string settings_template(std::string_view version)
{
    std::string t = "; Photo Studio PLUS settings. Remove the ; in front of a line to change it. Saving\r\n"
                    "; the file is enough: the game picks it up while it runs.\r\n\r\n" +
                    version_entry(version);
    std::string_view section;
    for (const SettingSpec& s : kSettings) {
        if (section != s.section) {
            section = s.section;
            t += "\r\n[" + std::string(section) + "]\r\n";
        }
        t += setting_entry(s);
    }
    return t;
}

// Brings the file of another version up to this one: sets the version and lists the settings
// the file does not mention yet, switched off. Every line already there stays as it is.
// Returns false when the file is of this version, and leaves it alone.
inline bool settings_update(std::string& text, std::string_view version)
{
    const auto had = ini_get(text, kVersionSection, kVersionKey);
    if (had && *had == version)
        return false;
    const bool crlf = text.empty() || text.find("\r\n") != std::string::npos;
    const auto own_eol = [&](std::string t) {
        if (!crlf)
            std::erase(t, '\r');
        return t;
    };
    const auto add = [&](size_t at, std::string t) {
        t = own_eol(std::move(t));
        if (at > 0 && text[at - 1] != '\n')
            t = own_eol("\r\n") + t;
        text.insert(at, t);
    };
    for (const SettingSpec& s : kSettings) {
        if (ini_mentions(text, s.section, s.key))
            continue;
        const IniSpot spot = ini_find(text, s.section, s.key);
        if (spot.section)
            add(spot.section_end, setting_entry(s));
        else
            add(text.size(), std::string(text.empty() ? "[" : "\r\n[") +
                                 s.section + "]\r\n" + setting_entry(s));
    }
    if (ini_find(text, kVersionSection, kVersionKey).section)
        ini_set(text, kVersionSection, kVersionKey, version);
    else
        add(ini_first_section(text), version_entry(version) + "\r\n");
    return true;
}

// All values the file's text gives. `bad` gets the key of a value that made no sense.
inline void settings_parse(std::string_view text, int (&out)[kSettingCount], const char** bad = nullptr)
{
    for (const SettingSpec& s : kSettings) {
        int& v = out[static_cast<size_t>(s.id)];
        v = s.def;
        if (const auto raw = ini_get(text, s.section, s.key); raw && !raw->empty()) {
            if (const auto n = setting_parse(s, *raw))
                v = *n;
            else if (bad)
                *bad = s.key;
        } else if (s.id == Setting::Exposure) {
            // Version 0.1 kept the shutter time in milliseconds.
            if (const auto ms = ini_get(text, s.section, "exposure_ms"))
                if (const auto n = ini_number(*ms); n && *n > 0 && *n <= 60000)
                    v = *n * 1000;
        }
    }
}

} // namespace core
