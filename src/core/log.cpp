#include "core/log.hpp"

#include "core/settings.hpp"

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
    return setting_on(Setting::DebugLog);
}

} // namespace core
