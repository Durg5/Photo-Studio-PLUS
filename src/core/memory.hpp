#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <type_traits>

namespace core {

// Copies `size` bytes from `address`; false (and nothing copied) if the read faults.
bool guarded_copy(void* dst, uintptr_t address, size_t size) noexcept;

// Copies `size` bytes to already-writable `address` (heap or data); false if it faults.
bool guarded_store(uintptr_t address, const void* src, size_t size) noexcept;

// Writes `bytes` at `address` in code or read-only data (temporarily lifting page
// protection, flushing the instruction cache). False if the region cannot be made writable.
bool write_protected(uintptr_t address, std::span<const uint8_t> bytes) noexcept;

template <class T>
    requires std::is_trivially_copyable_v<T>
std::optional<T> read(uintptr_t address) noexcept
{
    T value;
    if (!guarded_copy(&value, address, sizeof(T)))
        return std::nullopt;
    return value;
}

template <class T>
    requires std::is_trivially_copyable_v<T>
bool write(uintptr_t address, const T& value) noexcept
{
    // Plain data writes go through the same fault guard as reads.
    return write_protected(address, std::span(reinterpret_cast<const uint8_t*>(&value), sizeof(T)));
}

} // namespace core
