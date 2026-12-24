// Offline check of the settings file: reading, changing it in place, limits and steps.
//   cl /std:c++20 /EHsc /W4 /I src tests/settings_test.cpp
#include "check.hpp"
#include "core/settings_table.hpp"

using namespace core;

static int parsed(const char* text, Setting s)
{
    int v[kSettingCount];
    settings_parse(text, v);
    return v[static_cast<size_t>(s)];
}

int main()
{
    // Reading.
    CHECK(parsed("", Setting::ExposureFps) == 240);
    CHECK(parsed("[photo]\r\nexposure_fps = 300 ; smooth\r\n", Setting::ExposureFps) == 300);
    CHECK(parsed("[PHOTO]\nExposure_FPS=9999", Setting::ExposureFps) == 480);
    CHECK(parsed("[photo]\nexposure_fps=abc", Setting::ExposureFps) == 240);
    CHECK(parsed("[photo]\nexposure_fps=", Setting::ExposureFps) == 240);
    CHECK(parsed("[photo]\n;exposure_fps=60\nexposure_fps=90", Setting::ExposureFps) == 90);
    CHECK(parsed("[studio]\nexposure_fps=90", Setting::ExposureFps) == 240);
    CHECK(parsed("[photo]\nvehicle_hair=1\nexposure_fps=90", Setting::ExposureFps) == 90);
    CHECK(parsed("[photo]\nvehicle_hair=0", Setting::VehicleHairSync) == 1);
    CHECK(parsed("[photo]\nvehicle_hair_sync=off", Setting::VehicleHairSync) == 0);
    CHECK(parsed("[photo]\nvehicle_hair_sync=2", Setting::VehicleHairSync) == 1);
    CHECK(parsed("[photo]\nvehicle_hair_sync=on", Setting::VehicleHairSync) == 1);
    CHECK(parsed("[photo]", Setting::RealTime) == 0);
    CHECK(parsed("[photo]\nvehicle_real_time=on", Setting::RealTime) == 1);
    CHECK(parsed("[photo]\nformat=9", Setting::Format) == 0);
    CHECK(parsed("[photo]\nsuper_resolution=0", Setting::SuperRes) == 1);
    CHECK(parsed("[photo]\nmotion_blur=-1", Setting::MotionBlur) == -1);
    CHECK(parsed("[photo]\nexposure_ms=500", Setting::Exposure) == 500000);
    CHECK(parsed("[photo]\nexposure_ms=500\nexposure_us=0", Setting::Exposure) == 0);
    CHECK(parsed("[photo]\nexposure_us=70000000", Setting::Exposure) == 0);
    CHECK(parsed("[overlay]\nkey=F4", Setting::OverlayKey) == 0x73);
    CHECK(parsed("[overlay]\nkey=pgdn", Setting::OverlayKey) == 0x22);
    CHECK(parsed("[overlay]\nkey=off", Setting::OverlayKey) == 0);
    CHECK(parsed("[overlay]\nkey=113", Setting::OverlayKey) == 113);

    // Byte order marks and UTF-16, as editors save them.
    CHECK(parsed(ini_decode("\xEF\xBB\xBF[photo]\nformat=1").c_str(), Setting::Format) == 1);
    {
        const char plain[] = "[photo]\r\nformat=2";
        std::string wide("\xFF\xFE", 2);
        for (const char* c = plain; *c; ++c)
            wide += {*c, '\0'};
        CHECK(parsed(ini_decode(wide).c_str(), Setting::Format) == 2);
        CHECK(ini_decode(std::string("\xFF\xFE\xE9\x00\xAC\x20", 6)) == "\xC3\xA9\xE2\x82\xAC");
    }

    // Changing: everything else stays.
    {
        std::string t = "; mine\r\n[photo]\r\nformat = 0 ; png\r\n\r\n[debug]\r\ndebug=0";
        ini_set(t, "photo", "format", "3");
        CHECK(t == "; mine\r\n[photo]\r\nformat = 3 ; png\r\n\r\n[debug]\r\ndebug=0");
        ini_set(t, "photo", "sr_sharpen", "80");
        CHECK(t == "; mine\r\n[photo]\r\nformat = 3 ; png\r\nsr_sharpen=80\r\n\r\n[debug]\r\ndebug=0");
        ini_set(t, "debug", "x", "1");
        ini_set(t, "studio", "drive_source", "0");
        CHECK(t.ends_with("[debug]\r\ndebug=0\r\nx=1\r\n\r\n[studio]\r\ndrive_source=0\r\n"));
        std::string empty;
        ini_set(empty, "photo", "format", "1");
        CHECK(empty == "[photo]\r\nformat=1\r\n");
        std::string blank = "[photo]\nformat=\nx=1\n";
        ini_set(blank, "photo", "format", "4");
        CHECK(blank == "[photo]\nformat=4\nx=1\n");
    }

    // The file a first start writes changes nothing, and takes changes in the right section.
    {
        std::string t = settings_template("1.2.3");
        int v[kSettingCount];
        const char* bad = nullptr;
        settings_parse(t, v, &bad);
        CHECK(!bad);
        for (const SettingSpec& s : kSettings)
            CHECK(v[static_cast<size_t>(s.id)] == s.def);
        for (const SettingSpec& s : kSettings)
            ini_set(t, s.section, s.key, setting_text(s, s.steps.front()));
        settings_parse(t, v);
        for (const SettingSpec& s : kSettings)
            CHECK(v[static_cast<size_t>(s.id)] == s.steps.front());
        size_t sections = 0;
        for (size_t at = 0; (at = t.find("\n[", at)) != std::string::npos; ++at)
            ++sections;
        CHECK(sections == 7);
    }

    // An update: the user's values and lines stay, new settings are listed, once.
    {
        std::string t = settings_template("1.2.3");
        const std::string fresh = t;
        CHECK(!settings_update(t, "1.2.3") && t == fresh);
        CHECK(settings_update(t, "1.3.0"));
        CHECK(ini_get(t, "plugin", "version") == "1.3.0");
        ini_set(t, "plugin", "version", "1.2.3");
        CHECK(t == fresh); // nothing else changed

        for (const char* eol : {"\r\n", "\n"}) {
            const std::string e = eol;
            const std::string old = "; mine" + e + e + "[photo]" + e + "exposure_ms=500 ; half" + e +
                                    "format = 3" + e + "unknown=7" + e + e + "[overlay]" + e + "key=F4";
            t = old;
            CHECK(settings_update(t, "1.3.0"));
            int before[kSettingCount], after[kSettingCount];
            settings_parse(old, before);
            settings_parse(t, after);
            CHECK(std::equal(before, before + kSettingCount, after));
            CHECK(after[static_cast<size_t>(Setting::OverlayKey)] == 0x73);
            for (const char* line : {"; mine", "exposure_ms=500 ; half", "format = 3", "unknown=7", "key=F4"})
                CHECK(t.find(line + e) != std::string::npos);
            for (const SettingSpec& s : kSettings)
                CHECK(ini_mentions(t, s.section, s.key));
            CHECK(e == "\r\n" || t.find('\r') == std::string::npos);
            CHECK(t.starts_with("; mine" + e + e + "[plugin]" + e));
            const std::string once = t;
            CHECK(!settings_update(t, "1.3.0") && t == once);
        }
        t.clear();
        CHECK(settings_update(t, "1.3.0"));
        for (const SettingSpec& s : kSettings)
            CHECK(ini_mentions(t, s.section, s.key));
        CHECK(!ini_get(t, "photo", "format"));
    }

    // Every setting: the default is legal and reachable, steps move and stay in range, and
    // what is written reads back the same.
    for (const SettingSpec& s : kSettings) {
        CHECK(s.def >= s.min && s.def <= s.max);
        CHECK(std::find(s.steps.begin(), s.steps.end(), s.def) != s.steps.end());
        CHECK(std::is_sorted(s.steps.begin(), s.steps.end()));
        for (const int v : s.steps) {
            CHECK(v >= s.min && v <= s.max);
            CHECK(setting_parse(s, setting_text(s, v)) == v);
            CHECK(!setting_words(s, v).empty());
            for (const int dir : {-1, 1}) {
                const int n = setting_step(s, v, dir);
                CHECK(n >= s.min && n <= s.max);
                CHECK(n != v || v == s.steps.front() || v == s.steps.back());
            }
        }
    }
    const SettingSpec& fps = spec(Setting::ExposureFps);
    CHECK(setting_step(fps, 100, 1) == 120 && setting_step(fps, 100, -1) == 90);
    CHECK(setting_step(fps, 480, 1) == 480 && setting_step(fps, 30, -1) == 30);
    CHECK(setting_step(spec(Setting::Format), 4, 1) == 0);
    CHECK(setting_words(spec(Setting::Exposure), 16667) == "1/60 s");
    CHECK(setting_words(spec(Setting::Exposure), 500000) == "0.5 s");
    CHECK(setting_words(spec(Setting::Exposure), 8000000) == "8 s");

    std::printf(g_failed ? "%d checks failed\n" : "settings: all checks passed\n", g_failed);
    return g_failed != 0;
}
