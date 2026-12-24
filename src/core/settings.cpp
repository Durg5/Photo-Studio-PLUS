#include "core/settings.hpp"

#include "core/ini.hpp"
#include "core/log.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace core {
namespace {

constexpr DWORD kPollMs = 250;
constexpr ULONGLONG kWriteAfterMs = 400; // a held button changes a value many times
constexpr LONGLONG kMaxFile = 1 << 20;

template <size_t... I>
constexpr std::array<std::atomic<int>, sizeof...(I)> defaults(std::index_sequence<I...>)
{
    return {std::atomic<int>(kSettings[I].def)...};
}
std::array<std::atomic<int>, kSettingCount> g_values =
    defaults(std::make_index_sequence<kSettingCount>{});

std::mutex g_mutex; // the three below, and any change of g_values
std::condition_variable g_cv;
bool g_stop = false;
uint32_t g_unsaved = 0; // one bit per setting changed from a menu
ULONGLONG g_changed_at = 0;
static_assert(kSettingCount <= 32);

// Never destroyed: a process that ends without unloading the plugin must not trip over it.
std::thread& g_thread = *new std::thread;

struct Stamp {
    ULONGLONG time = 0, size = 0;
    bool exists = false;
    bool operator==(const Stamp&) const = default;
};

Stamp stamp_of(const std::wstring& path) noexcept
{
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (path.empty() || !GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d))
        return {};
    return {(ULONGLONG{d.ftLastWriteTime.dwHighDateTime} << 32) | d.ftLastWriteTime.dwLowDateTime,
            (ULONGLONG{d.nFileSizeHigh} << 32) | d.nFileSizeLow, true};
}

// False when the file cannot be read now (an editor may hold it).
bool read_file(const std::wstring& path, std::string& out)
{
    const HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                 nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(f, &size) && size.QuadPart <= kMaxFile;
    if (ok) {
        std::string bytes(static_cast<size_t>(size.QuadPart), '\0');
        DWORD got = 0;
        ok = bytes.empty() ||
             (ReadFile(f, bytes.data(), static_cast<DWORD>(bytes.size()), &got, nullptr) &&
              got == bytes.size());
        if (ok)
            out = ini_decode(bytes);
    }
    CloseHandle(f);
    return ok;
}

// Written beside the file and moved over it, so nothing ever sees half a file.
bool write_file(const std::wstring& path, const std::string& text)
{
    const std::wstring temp = path + L".new";
    const HANDLE f = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE)
        return false;
    DWORD put = 0;
    const bool ok = WriteFile(f, text.data(), static_cast<DWORD>(text.size()), &put, nullptr) &&
                    put == text.size();
    CloseHandle(f);
    if (ok && MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
        return true;
    DeleteFileW(temp.c_str());
    return false;
}

std::mutex g_looks_mutex;
Look g_own_looks[kOwnLooks];

std::wstring looks_path()
{
    std::wstring p = ini_path();
    return p.size() > 4 ? p.substr(0, p.size() - 4) + L"-looks.ini" : std::wstring{};
}

void take_looks(const std::string& text)
{
    Look next[kOwnLooks];
    for (int i = 0; i < kOwnLooks; ++i) {
        const char* bad = nullptr;
        next[i] = look_parse(text, i, &bad);
        if (bad)
            PSP_WARN("looks: '%s' of My Look %d is not one or three numbers; left neutral", bad, i + 1);
    }
    std::lock_guard lock(g_looks_mutex);
    std::copy(std::begin(next), std::end(next), g_own_looks);
}

// Reads the looks file again once it has stopped changing.
void follow_looks(const std::wstring& path, Stamp& seen, Stamp& last)
{
    const Stamp now = stamp_of(path);
    std::string text;
    if (now.exists && now.size && now == last && now != seen && read_file(path, text)) {
        seen = now;
        take_looks(text);
        PSP_INFO("looks: your own looks were read again");
    }
    last = now;
}

// Takes the file's values, except those changed from a menu and not written yet.
void take(const std::string& text, bool first)
{
    int next[kSettingCount];
    const char* bad = nullptr;
    settings_parse(text, next, &bad);
    if (bad)
        PSP_WARN("settings: the value of '%s' is not one I know; using its default", bad);
    std::lock_guard lock(g_mutex);
    for (size_t i = 0; i < kSettingCount; ++i) {
        const int before = g_values[i].load(std::memory_order_relaxed);
        if ((g_unsaved & (1u << i)) || before == next[i])
            continue;
        g_values[i].store(next[i], std::memory_order_relaxed);
        const SettingSpec& s = kSettings[i];
        if (first)
            PSP_INFO("settings: %s = %s", s.key, setting_text(s, next[i]).c_str());
        else
            PSP_INFO("settings: %s %s -> %s, from the file (%s)", s.key,
                     setting_text(s, before).c_str(), setting_text(s, next[i]).c_str(),
                     applies_words(s.applies));
    }
}

// Puts the unsaved values into the file. True when nothing is left to write.
bool save(const std::wstring& path, Stamp& seen)
{
    uint32_t bits = 0;
    int values[kSettingCount];
    {
        std::lock_guard lock(g_mutex);
        bits = g_unsaved;
        for (size_t i = 0; i < kSettingCount; ++i)
            values[i] = g_values[i].load(std::memory_order_relaxed);
    }
    if (!bits)
        return true;
    std::string text;
    const Stamp before = stamp_of(path);
    if (before.exists && !read_file(path, text))
        return false;
    if (before != seen)
        take(text, false); // an edit made in the meantime
    for (size_t i = 0; i < kSettingCount; ++i)
        if (bits & (1u << i))
            ini_set(text, kSettings[i].section, kSettings[i].key,
                    setting_text(kSettings[i], values[i]));
    if (!write_file(path, text))
        return false;
    seen = stamp_of(path);
    std::lock_guard lock(g_mutex);
    for (size_t i = 0; i < kSettingCount; ++i)
        if ((bits & (1u << i)) && g_values[i].load(std::memory_order_relaxed) == values[i])
            g_unsaved &= ~(1u << i);
    return g_unsaved == 0;
}

// Brings the file of another version up to this one; see settings_update. The old file is kept
// first, and without that copy nothing is changed.
void update_file(const std::wstring& path, std::string text, Stamp& seen, const char* version)
{
    const auto had = ini_get(text, kVersionSection, kVersionKey);
    const std::string from = had && !had->empty() ? std::string(*had) : "an earlier version";
    if (!settings_update(text, version))
        return;
    if (stamp_of(path) != seen)
        return; // being edited; the next start does it
    if (!CopyFileW(path.c_str(), (path + L".bak").c_str(), FALSE) || !write_file(path, text)) {
        PSP_WARN("settings: the file could not be brought up to %s; your settings are used as they are",
                 version);
        return;
    }
    seen = stamp_of(path);
    PSP_INFO("settings: file updated from %s to %s; your settings were kept", from.c_str(), version);
}

void follow(std::wstring path, Stamp seen, std::wstring looks, Stamp looks_seen)
{
    Stamp last = seen, looks_last = looks_seen;
    bool told = false;
    for (;;) {
        bool stop = false, write = false;
        {
            std::unique_lock lock(g_mutex);
            g_cv.wait_for(lock, std::chrono::milliseconds(kPollMs), [] { return g_stop; });
            stop = g_stop;
            write = g_unsaved && (stop || GetTickCount64() - g_changed_at >= kWriteAfterMs);
        }
        try {
            if (write && !save(path, seen) && !told && !stop) {
                told = true;
                PSP_WARN("settings: the file cannot be written now; trying again");
            } else if (write) {
                told = false;
            }
            if (stop)
                return;
            // Read once the file has stopped changing: an editor may empty it first and fill
            // it after, or replace it. A missing or empty file changes nothing.
            const Stamp now = stamp_of(path);
            if (now.exists && now.size && now == last && now != seen) {
                std::string text;
                if (read_file(path, text)) {
                    seen = now;
                    take(text, false);
                }
            }
            last = now;
            follow_looks(looks, looks_seen, looks_last);
        } catch (...) {
            if (stop)
                return;
        }
    }
}

} // namespace

void settings_start(const char* version) noexcept
{
    if (g_thread.joinable())
        return;
    try {
        const std::wstring path = ini_path();
        Stamp at = stamp_of(path);
        if (!path.empty() && !at.exists && GetLastError() == ERROR_FILE_NOT_FOUND &&
            write_file(path, settings_template(version)))
            at = stamp_of(path);
        std::string text;
        char shown[MAX_PATH * 3] = {};
        WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, shown, sizeof shown, nullptr, nullptr);
        PSP_INFO("settings: following %s%s", shown, at.exists ? "" : " (not there yet)");
        const bool ok = at.exists && read_file(path, text);
        if (ok) {
            take(text, true);
            update_file(path, text, at, version);
        }
        const std::wstring looks = looks_path();
        Stamp looks_at = stamp_of(looks);
        if (!looks.empty() && !looks_at.exists && GetLastError() == ERROR_FILE_NOT_FOUND &&
            write_file(looks, kLooksFile))
            looks_at = stamp_of(looks);
        std::string looks_text;
        if (looks_at.exists && read_file(looks, looks_text))
            take_looks(looks_text);
        else
            looks_at = {};
        g_stop = false;
        if (!path.empty())
            g_thread = std::thread(follow, path, ok ? at : Stamp{}, looks, looks_at);
    } catch (...) {
        PSP_WARN("settings: the file is not followed; changes need a restart");
    }
}

void settings_stop() noexcept
{
    {
        std::lock_guard lock(g_mutex);
        g_stop = true;
    }
    g_cv.notify_all();
    if (g_thread.joinable())
        g_thread.join();
}

int setting(Setting s) noexcept
{
    return g_values[static_cast<size_t>(s)].load(std::memory_order_relaxed);
}

void setting_set(Setting s, int value) noexcept
{
    const SettingSpec& d = spec(s);
    const int v = std::clamp(value, d.min, d.max);
    std::lock_guard lock(g_mutex);
    if (g_values[static_cast<size_t>(s)].exchange(v, std::memory_order_relaxed) == v)
        return;
    g_unsaved |= 1u << static_cast<size_t>(s);
    g_changed_at = GetTickCount64();
}

bool own_look(int own, Look& out) noexcept
{
    if (own < 0 || own >= kOwnLooks)
        return false;
    std::unique_lock lock(g_looks_mutex, std::try_to_lock);
    if (lock)
        out = g_own_looks[own];
    return lock.owns_lock();
}

} // namespace core
