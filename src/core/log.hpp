#pragma once

#include <vise.hpp>

namespace core {

// Binds the logger to the live host (nullptr unbinds). Lines logged while unbound are dropped.
void log_bind(const vise::Host* host) noexcept;

#if defined(__clang__)
__attribute__((format(printf, 2, 3)))
#endif
void log(vise_log_level_t level, const char* fmt, ...) noexcept;

// True when `debug=1` is set under [debug] in PhotoStudioPlus.ini next to the plugin: the
// repeating diagnostic lines (once a second, or per job) are logged only then.
bool log_debug() noexcept;

} // namespace core

#define PSP_INFO(...) ::core::log(VISE_LOG_INFO, __VA_ARGS__)
#define PSP_WARN(...) ::core::log(VISE_LOG_WARN, __VA_ARGS__)
#define PSP_ERROR(...) ::core::log(VISE_LOG_ERROR, __VA_ARGS__)
#define PSP_DEBUG(...)                                                                     \
    do {                                                                                   \
        if (::core::log_debug())                                                           \
            ::core::log(VISE_LOG_INFO, __VA_ARGS__);                                       \
    } while (0)
