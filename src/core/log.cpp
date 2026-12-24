#include "core/log.hpp"

#include "core/settings.hpp"
#include "core/trace.hpp"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <string_view>

#include <windows.h>

namespace core {
namespace {
std::atomic<const vise::Host*> g_host{nullptr};

constexpr size_t kHostLine = 511; // longest line given to the host

void say(vise_log_level_t level, const char* fmt, va_list args) noexcept
{
    const vise::Host* host = g_host.load(std::memory_order_acquire);
    if (!host || !*host)
        return;
    char line[2048];
    const int n = std::vsnprintf(line, sizeof line, fmt, args);
    if (n <= 0)
        return;
    const size_t len = static_cast<size_t>(n) < sizeof line ? static_cast<size_t>(n) : sizeof line - 1;
    trace_logged(level, std::string_view(line, len));
    host->log(level, std::string_view(line, len < kHostLine ? len : kHostLine));
}
} // namespace

void log_bind(const vise::Host* host) noexcept
{
    g_host.store(host, std::memory_order_release);
}

void log(vise_log_level_t level, const char* fmt, ...) noexcept
{
    va_list args;
    va_start(args, fmt);
    say(level, fmt, args);
    va_end(args);
}

void log_some(bool keep, const char* fmt, ...) noexcept
{
    if (!log_debug() || (!keep && !trace_on()))
        return;
    va_list args;
    va_start(args, fmt);
    if (keep) {
        say(VISE_LOG_INFO, fmt, args);
    } else {
        char line[2048];
        if (std::vsnprintf(line, sizeof line, fmt, args) > 0)
            trace_logged(VISE_LOG_INFO, line);
    }
    va_end(args);
}

bool log_debug() noexcept
{
    return setting_on(Setting::DebugLog) || trace_on();
}

} // namespace core
