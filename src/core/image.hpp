#pragma once

#include <cstdint>
#include <span>

#include <vise.hpp>

namespace core {

// The matched game image as VISE reports it.
struct Image {
    uintptr_t base = 0;
    uint64_t size = 0;
    uint32_t stamp = 0;

    [[nodiscard]] uintptr_t at(uint32_t rva) const noexcept { return base + rva; }
    [[nodiscard]] bool contains(uintptr_t address) const noexcept
    {
        return address >= base && address - base < size;
    }
};

// Reads the matched image from the host. False when no image is matched yet.
bool image_query(const vise::Host& host, Image& out) noexcept;

// The bound image (set once by image_bind after the identity check passes).
const Image& image() noexcept;
void image_bind(const Image& img) noexcept;
bool image_bound() noexcept;

// True when the image's bytes at `rva` equal `expected`.
bool image_matches(uint32_t rva, std::span<const uint8_t> expected) noexcept;

} // namespace core
