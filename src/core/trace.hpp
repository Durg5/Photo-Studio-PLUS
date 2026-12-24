#pragma once

#include <vise.hpp>

#include <string>
#include <string_view>

namespace core {

// Super debug (`super_debug=1` under [debug]): everything the plugin logs, and much more, goes
// with a time, a thread and a photo number into its own files in a "Super debug" folder
// beside the photos: one log per game start, and one report per photo under the photo's own
// name. Lines are collected in memory and written by a thread of their own, so a hook only
// pays for putting its line together. Everything here is safe from any thread, and does
// nothing while super debug is off.
bool trace_on() noexcept;

void trace(const char* fmt, ...) noexcept;
// A line that core::log also gives to the host.
void trace_logged(vise_log_level_t level, std::string_view line) noexcept;

// Something that has a value now ("lens", "menu Filter"). Every photo's report starts with all of
// them. trace_state also writes a line when the value differs from the last one.
void trace_state(const char* key, const char* fmt, ...) noexcept;
void trace_quiet(const char* key, const char* fmt, ...) noexcept;
// Drops the values whose key starts with `prefix`.
void trace_forget(const char* prefix) noexcept;

// Where the photos go; nothing is written before this is known.
void trace_start(const std::wstring& photo_folder) noexcept;
void trace_stop() noexcept;

// One photo, on the capture thread: lines between begin and end make up its report.
// trace_photo names a file written for it; the first one names the report too.
void trace_shot_begin() noexcept;
void trace_photo(const std::wstring& path) noexcept;
// Path for an extra picture beside the report; empty while no photo is under way.
std::wstring trace_side_path(const wchar_t* suffix) noexcept;
void trace_shot_end() noexcept;

} // namespace core

#define PSP_TRACE(...)                                                                     \
    do {                                                                                   \
        if (::core::trace_on())                                                            \
            ::core::trace(__VA_ARGS__);                                                    \
    } while (0)
