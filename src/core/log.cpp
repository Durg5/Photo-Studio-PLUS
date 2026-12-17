#include "core/log.hpp"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <string_view>

#include <windows.h>

namespace core {
namespace {
std::atomic<const vise::Host*> g_host{nullptr};
}

void log_bind(const vise::Host* host) noexcept
{
    g_host.store(host, std::memory_order_release);
}

void log(vise_log_level_t level, const char* fmt, ...) noexcept
{
    const vise::Host* host = g_host.load(std::memory_order_acquire);
    if (!host || !*host)
        return;
    char line[512];
    va_list args;
    va_start(args, fmt);
    const int n = std::vsnprintf(line, sizeof line, fmt, args);
    va_end(args);
    if (n <= 0)
        return;
    const size_t len = static_cast<size_t>(n) < sizeof line ? static_cast<size_t>(n) : sizeof line - 1;
    host->log(level, std::string_view(line, len));
}

bool log_debug() noexcept
{
    // Read once per load: 0 unknown, 1 off, 2 on.
    static std::atomic<int> s_state{0};
    int st = s_state.load(std::memory_order_relaxed);
    if (st == 0) {
        HMODULE self = nullptr;
        wchar_t path[MAX_PATH] = {};
        st = 1;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&log_debug), &self) &&
            GetModuleFileNameW(self, path, MAX_PATH)) {
            std::wstring ini = path;
            const size_t dot = ini.find_last_of(L'.');
            ini = (dot == std::wstring::npos ? ini : ini.substr(0, dot)) + L".ini";
            if (GetPrivateProfileIntW(L"debug", L"debug", 0, ini.c_str()) != 0)
                st = 2;
        }
        s_state.store(st, std::memory_order_relaxed);
    }
    return st == 2;
}

} // namespace core
