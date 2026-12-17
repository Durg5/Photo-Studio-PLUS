#include "core/image.hpp"

#include "core/memory.hpp"

#include <array>
#include <atomic>
#include <cstring>

namespace core {
namespace {
Image g_image{};
std::atomic<bool> g_bound{false};
} // namespace

bool image_query(const vise::Host& host, Image& out) noexcept
{
    vise_target_image_info_v1 info{};
    info.size = sizeof info;
    if (host.target_image(&info) != VISE_OK || info.base_address == 0)
        return false;
    out.base = static_cast<uintptr_t>(info.base_address);
    out.size = info.image_size;
    out.stamp = info.coff_timestamp;
    return true;
}

const Image& image() noexcept { return g_image; }

void image_bind(const Image& img) noexcept
{
    g_image = img;
    g_bound.store(true, std::memory_order_release);
}

bool image_bound() noexcept { return g_bound.load(std::memory_order_acquire); }

bool image_matches(uint32_t rva, std::span<const uint8_t> expected) noexcept
{
    if (!image_bound() || expected.empty() || expected.size() > 64)
        return false;
    if (static_cast<uint64_t>(rva) + expected.size() > g_image.size)
        return false;
    std::array<uint8_t, 64> actual{};
    if (!guarded_copy(actual.data(), g_image.at(rva), expected.size()))
        return false;
    return std::memcmp(actual.data(), expected.data(), expected.size()) == 0;
}

} // namespace core
