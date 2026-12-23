#pragma once

// Reading and changing the text of a settings file, with no system dependency
// (tests/settings_test.cpp runs it offline). Changing a value keeps everything else in the
// file as it is: comments, order, line endings and lines this plugin does not know.

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>

namespace core {

inline std::string_view ini_trim(std::string_view s) noexcept
{
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!s.empty() && space(s.front()))
        s.remove_prefix(1);
    while (!s.empty() && space(s.back()))
        s.remove_suffix(1);
    return s;
}

inline bool ini_same(std::string_view a, std::string_view b) noexcept
{
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i])))
            return false;
    return true;
}

// The bytes of a settings file as plain text: editors may save it with a byte order mark or
// as UTF-16. Everything this plugin looks for is ASCII.
inline std::string ini_decode(std::string_view bytes)
{
    const auto u = [&](size_t i) { return static_cast<unsigned char>(bytes[i]); };
    if (bytes.size() >= 3 && u(0) == 0xEF && u(1) == 0xBB && u(2) == 0xBF)
        return std::string(bytes.substr(3));
    if (bytes.size() >= 2 && u(0) == 0xFF && u(1) == 0xFE) {
        std::string out;
        const auto unit = [&](size_t i) { return static_cast<uint32_t>(u(i) | (u(i + 1) << 8)); };
        for (size_t i = 2; i + 1 < bytes.size(); i += 2) {
            uint32_t c = unit(i);
            if (c >= 0xD800 && c < 0xDC00 && i + 3 < bytes.size()) {
                c = 0x10000 + ((c - 0xD800) << 10) + (unit(i + 2) & 0x3FF);
                i += 2;
            }
            const auto put = [&](uint32_t v) { out.push_back(static_cast<char>(v)); };
            if (c < 0x80) {
                put(c);
            } else if (c < 0x800) {
                put(0xC0 | (c >> 6));
                put(0x80 | (c & 0x3F));
            } else if (c < 0x10000) {
                put(0xE0 | (c >> 12));
                put(0x80 | ((c >> 6) & 0x3F));
                put(0x80 | (c & 0x3F));
            } else {
                put(0xF0 | (c >> 18));
                put(0x80 | ((c >> 12) & 0x3F));
                put(0x80 | ((c >> 6) & 0x3F));
                put(0x80 | (c & 0x3F));
            }
        }
        return out;
    }
    return std::string(bytes);
}

// Where a value sits in the text; `end` leaves out a trailing comment.
struct IniSpot {
    bool found = false;
    size_t begin = 0, end = 0;
    bool section = false;     // the section exists
    size_t section_end = 0;   // where a new line for it belongs
};

// The first line that sets `key` under [section], as the system's own reader picks it.
inline IniSpot ini_find(std::string_view text, std::string_view section, std::string_view key) noexcept
{
    IniSpot spot;
    bool inside = false;
    for (size_t at = 0; at < text.size();) {
        size_t eol = text.find('\n', at);
        const size_t next = eol == std::string_view::npos ? text.size() : eol + 1;
        if (eol == std::string_view::npos)
            eol = text.size();
        const std::string_view line = ini_trim(text.substr(at, eol - at));
        if (!line.empty() && line.front() == '[') {
            if (spot.section)
                break; // only the first such section counts
            const size_t close = line.find(']');
            inside = close != std::string_view::npos &&
                     ini_same(ini_trim(line.substr(1, close - 1)), section);
            if (inside) {
                spot.section = true;
                spot.section_end = next;
            }
        } else if (inside && !line.empty()) {
            spot.section_end = next;
            const size_t eq = line.find('=');
            if (line.front() != ';' && line.front() != '#' && eq != std::string_view::npos &&
                ini_same(ini_trim(line.substr(0, eq)), key)) {
                std::string_view value = line.substr(eq + 1);
                if (const size_t note = value.find_first_of(";#"); note != std::string_view::npos)
                    value = value.substr(0, note);
                value = ini_trim(value);
                spot.found = true;
                spot.begin = value.empty()
                                 ? static_cast<size_t>(line.data() - text.data()) + eq + 1
                                 : static_cast<size_t>(value.data() - text.data());
                spot.end = spot.begin + value.size();
                return spot;
            }
        }
        at = next;
    }
    return spot;
}

inline std::optional<std::string_view> ini_get(std::string_view text, std::string_view section,
                                               std::string_view key) noexcept
{
    const IniSpot s = ini_find(text, section, key);
    if (!s.found)
        return std::nullopt;
    return text.substr(s.begin, s.end - s.begin);
}

inline void ini_set(std::string& text, std::string_view section, std::string_view key,
                    std::string_view value)
{
    const IniSpot s = ini_find(text, section, key);
    if (s.found) {
        text.replace(s.begin, s.end - s.begin, value);
        return;
    }
    const std::string eol = text.empty() || text.find("\r\n") != std::string::npos ? "\r\n" : "\n";
    std::string line = std::string(key) + "=" + std::string(value) + eol;
    size_t at = s.section_end;
    if (!s.section) {
        at = text.size();
        line = (text.empty() ? "" : eol) + "[" + std::string(section) + "]" + eol + line;
    }
    if (at > 0 && text[at - 1] != '\n')
        line = eol + line;
    text.insert(at, line);
}

// Whether [section] has a line for `key`, in use or switched off by a leading ';' or '#'.
inline bool ini_mentions(std::string_view text, std::string_view section, std::string_view key) noexcept
{
    bool inside = false;
    for (size_t at = 0; at < text.size();) {
        const size_t eol = std::min(text.find('\n', at), text.size());
        std::string_view line = ini_trim(text.substr(at, eol - at));
        at = eol + 1;
        if (!line.empty() && line.front() == '[') {
            const size_t close = line.find(']');
            inside = close != std::string_view::npos && ini_same(ini_trim(line.substr(1, close - 1)), section);
            continue;
        }
        while (!line.empty() && (line.front() == ';' || line.front() == '#'))
            line = ini_trim(line.substr(1));
        const size_t eq = line.find('=');
        if (inside && eq != std::string_view::npos && ini_same(ini_trim(line.substr(0, eq)), key))
            return true;
    }
    return false;
}

// Where the first [section] line starts; the end of the text when there is none.
inline size_t ini_first_section(std::string_view text) noexcept
{
    for (size_t at = 0; at < text.size();) {
        const size_t eol = std::min(text.find('\n', at), text.size());
        const std::string_view line = ini_trim(text.substr(at, eol - at));
        if (!line.empty() && line.front() == '[')
            return at;
        at = eol + 1;
    }
    return text.size();
}

// A whole number, or on/off, true/false, yes/no. Nothing when it is something else.
inline std::optional<int> ini_number(std::string_view v)
{
    v = ini_trim(v);
    if (ini_same(v, "on") || ini_same(v, "true") || ini_same(v, "yes"))
        return 1;
    if (ini_same(v, "off") || ini_same(v, "false") || ini_same(v, "no"))
        return 0;
    if (v.empty() || v.size() > 11)
        return std::nullopt;
    const std::string z(v);
    char* end = nullptr;
    const long long n = std::strtoll(z.c_str(), &end, 10);
    if (*end != '\0')
        return std::nullopt;
    return n > 2147483647LL ? 2147483647 : n < -2147483647LL ? -2147483647 : static_cast<int>(n);
}

} // namespace core
