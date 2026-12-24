#include "core/trace.hpp"

#include "core/settings.hpp"

#include <windows.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <map>
#include <mutex>
#include <thread>

namespace core {
namespace {

constexpr size_t kMaxWaiting = 16u << 20; // lines nobody could write yet

struct Value {
    std::string text;
    ULONGLONG at = 0;
};

std::mutex g_mutex; // everything below
std::condition_variable g_cv;
std::string g_waiting;                 // for the session log
std::string g_report;                  // the photo under way
std::map<std::string, Value> g_values;
std::wstring g_folder;
std::wstring g_first_photo;            // first file of the photo under way
std::wstring g_files;                  // all of them, one per line
bool g_in_shot = false;
bool g_stop = false;
bool g_lost = false;
unsigned g_shot = 0;
ULONGLONG g_shot_from = 0;
// Never destroyed: a process that ends without unloading the plugin must not trip over it.
std::thread& g_thread = *new std::thread;

std::string narrow(const std::wstring& w)
{
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0,
                                      nullptr, nullptr);
    std::string s(static_cast<size_t>(n > 0 ? n : 0), '\0');
    if (n > 0)
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr,
                            nullptr);
    return s;
}

// Call with g_mutex held.
void put(std::string_view text)
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    char head[96];
    int n = std::snprintf(head, sizeof head, "%02u:%02u:%02u.%03u %5lu ", t.wHour, t.wMinute, t.wSecond,
                          t.wMilliseconds, GetCurrentThreadId());
    if (g_in_shot)
        n += std::snprintf(head + n, sizeof head - static_cast<size_t>(n), "#%u +%llu ", g_shot,
                           static_cast<unsigned long long>(GetTickCount64() - g_shot_from));
    std::string line(head, static_cast<size_t>(n));
    line.append("| ").append(text).append("\n");
    if (g_waiting.size() + line.size() < kMaxWaiting)
        g_waiting += line;
    else
        g_lost = true;
    if (g_in_shot)
        g_report += line;
}

bool write_all(HANDLE f, const std::string& text) noexcept
{
    DWORD done = 0;
    return WriteFile(f, text.data(), static_cast<DWORD>(text.size()), &done, nullptr) &&
           done == text.size();
}

void writer()
{
    HANDLE f = INVALID_HANDLE_VALUE;
    for (;;) {
        std::string text;
        std::wstring folder;
        bool stop = false;
        {
            std::unique_lock lock(g_mutex);
            g_cv.wait_for(lock, std::chrono::milliseconds(100), [] { return g_stop; });
            stop = g_stop;
            text.swap(g_waiting);
            folder = g_folder;
            if (g_lost) {
                g_lost = false;
                text += "(lines were lost here: too many at once)\n";
            }
        }
        if (!text.empty() && !folder.empty()) {
            if (f == INVALID_HANDLE_VALUE) {
                CreateDirectoryW(folder.c_str(), nullptr);
                SYSTEMTIME t;
                GetLocalTime(&t);
                wchar_t name[64];
                swprintf_s(name, L"\\Session %04u-%02u-%02u %02u.%02u.%02u.log", t.wYear, t.wMonth,
                           t.wDay, t.wHour, t.wMinute, t.wSecond);
                f = CreateFileW((folder + name).c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            }
            if (f != INVALID_HANDLE_VALUE)
                (void)write_all(f, text);
        }
        if (stop)
            break;
    }
    if (f != INVALID_HANDLE_VALUE)
        CloseHandle(f);
}

void remember(const char* key, const char* text, bool say) noexcept
{
    try {
        std::lock_guard lock(g_mutex);
        Value& v = g_values[key];
        if (say && v.text != text) {
            std::string line = std::string(key) + ": ";
            if (!v.text.empty())
                line.append(v.text).append("  ->  ");
            put(line.append(text));
        }
        v.text = text;
        v.at = GetTickCount64();
    } catch (...) {
    }
}

std::wstring stem_locked()
{
    const size_t slash = g_first_photo.find_last_of(L"\\/");
    const size_t dot = g_first_photo.find_last_of(L'.');
    if (slash == std::wstring::npos || dot == std::wstring::npos || dot < slash)
        return {};
    return g_first_photo.substr(slash + 1, dot - slash - 1);
}

} // namespace

bool trace_on() noexcept
{
    return setting_on(Setting::SuperDebug);
}

void trace(const char* fmt, ...) noexcept
{
    if (!trace_on())
        return;
    char line[2048];
    va_list args;
    va_start(args, fmt);
    const int n = std::vsnprintf(line, sizeof line, fmt, args);
    va_end(args);
    if (n <= 0)
        return;
    try {
        std::lock_guard lock(g_mutex);
        put(line);
    } catch (...) {
    }
}

void trace_logged(vise_log_level_t level, std::string_view line) noexcept
{
    if (!trace_on())
        return;
    try {
        std::string text(level == VISE_LOG_ERROR ? "ERROR " : level == VISE_LOG_WARN ? "WARNING " : "");
        text.append(line);
        std::lock_guard lock(g_mutex);
        put(text);
    } catch (...) {
    }
}

void trace_state(const char* key, const char* fmt, ...) noexcept
{
    if (!trace_on())
        return;
    char text[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(text, sizeof text, fmt, args);
    va_end(args);
    remember(key, text, true);
}

void trace_quiet(const char* key, const char* fmt, ...) noexcept
{
    if (!trace_on())
        return;
    char text[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(text, sizeof text, fmt, args);
    va_end(args);
    remember(key, text, false);
}

void trace_forget(const char* prefix) noexcept
{
    if (!trace_on())
        return;
    std::lock_guard lock(g_mutex);
    std::erase_if(g_values, [&](const auto& v) { return v.first.starts_with(prefix); });
}

void trace_start(const std::wstring& photo_folder) noexcept
{
    try {
        std::lock_guard lock(g_mutex);
        if (photo_folder.empty() || g_thread.joinable())
            return;
        g_folder = photo_folder + L"\\Super debug";
        g_stop = false;
        g_thread = std::thread(writer);
    } catch (...) {
    }
}

void trace_stop() noexcept
{
    {
        std::lock_guard lock(g_mutex);
        g_stop = true;
    }
    g_cv.notify_all();
    if (g_thread.joinable())
        g_thread.join();
}

void trace_shot_begin() noexcept
{
    if (!trace_on())
        return;
    try {
        std::lock_guard lock(g_mutex);
        g_report.clear();
        g_first_photo.clear();
        g_files.clear();
        ++g_shot;
        g_shot_from = GetTickCount64();
        g_in_shot = true;
        put("======== photo " + std::to_string(g_shot) + " begins ========");
        for (const SettingSpec& s : kSettings)
            put(std::string("setting ") + s.section + "." + s.key + " = " +
                setting_text(s, setting(s.id)) + " (" + s.label + ": " +
                setting_words(s, setting(s.id)) + ")");
        for (const auto& [key, v] : g_values) {
            char age[48];
            std::snprintf(age, sizeof age, "  (%.1f s ago)",
                          static_cast<double>(g_shot_from - (v.at < g_shot_from ? v.at : g_shot_from)) / 1000.0);
            put("state " + key + ": " + v.text + age);
        }
    } catch (...) {
    }
}

void trace_photo(const std::wstring& path) noexcept
{
    if (!trace_on())
        return;
    try {
        WIN32_FILE_ATTRIBUTE_DATA d{};
        const bool there = GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d) != 0;
        const unsigned long long size =
            there ? (static_cast<unsigned long long>(d.nFileSizeHigh) << 32) | d.nFileSizeLow : 0;
        std::lock_guard lock(g_mutex);
        if (!g_in_shot)
            return;
        if (g_first_photo.empty())
            g_first_photo = path;
        g_files += path + L"\n";
        put("file " + narrow(path) + (there ? ", " + std::to_string(size) + " bytes" : ", MISSING"));
    } catch (...) {
    }
}

std::wstring trace_side_path(const wchar_t* suffix) noexcept
{
    if (!trace_on())
        return {};
    try {
        std::lock_guard lock(g_mutex);
        const std::wstring stem = stem_locked();
        if (!g_in_shot || stem.empty() || g_folder.empty())
            return {};
        CreateDirectoryW(g_folder.c_str(), nullptr);
        return g_folder + L"\\" + stem + suffix;
    } catch (...) {
        return {};
    }
}

void trace_shot_end() noexcept
{
    // Also when super debug was switched off in the middle of a photo.
    try {
        std::string report;
        std::wstring path;
        {
            std::lock_guard lock(g_mutex);
            if (!g_in_shot)
                return;
            put("files of this photo: " + (g_files.empty() ? std::string("NONE") : narrow(g_files)));
            put("======== photo " + std::to_string(g_shot) + " ends ========");
            g_in_shot = false;
            report.swap(g_report);
            std::wstring stem = stem_locked();
            if (stem.empty()) {
                SYSTEMTIME t;
                GetLocalTime(&t);
                wchar_t name[64];
                swprintf_s(name, L"No photo %04u-%02u-%02u %02u.%02u.%02u", t.wYear, t.wMonth, t.wDay,
                           t.wHour, t.wMinute, t.wSecond);
                stem = name;
            }
            if (g_folder.empty())
                return;
            CreateDirectoryW(g_folder.c_str(), nullptr);
            path = g_folder + L"\\" + stem + L".txt";
        }
        const HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
                                     FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f == INVALID_HANDLE_VALUE)
            return;
        (void)write_all(f, report);
        CloseHandle(f);
    } catch (...) {
    }
}

} // namespace core
