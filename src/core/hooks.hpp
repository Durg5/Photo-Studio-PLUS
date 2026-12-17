#pragma once

#include <cstdint>
#include <span>

#include <vise.hpp>

namespace core {

void hooks_bind(const vise::Host* host) noexcept;

// Places `detour` in front of the game function at `rva` through VISE's hook
// engine, guarded by the function's expected first bytes. `original` receives
// the callable original. Logs the outcome; returns true when live.
bool hook_install(const char* name, uint32_t rva, void* detour, void** original,
                  std::span<const uint8_t> expected) noexcept;

template <class Fn>
bool hook(const char* name, uint32_t rva, Fn* detour, Fn** original,
          std::span<const uint8_t> expected) noexcept
{
    return hook_install(name, rva, reinterpret_cast<void*>(detour),
                        reinterpret_cast<void**>(original), expected);
}

// Removes every hook this plugin placed (VISE also does this on unload).
void hooks_remove_all() noexcept;

} // namespace core
