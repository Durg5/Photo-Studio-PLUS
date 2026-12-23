#include "core/hooks.hpp"

#include "core/log.hpp"

#include <array>
#include <mutex>

namespace core {
namespace {

struct Entry {
    const char* name = nullptr;
    vise_handle_t handle{};
};

const vise::Host* g_host = nullptr;
std::mutex g_mutex;
std::array<Entry, 64> g_hooks{};
size_t g_count = 0;

} // namespace

void hooks_bind(const vise::Host* host) noexcept { g_host = host; }

bool hook_install(const char* name, uint32_t rva, void* detour, void** original,
                  std::span<const uint8_t> expected) noexcept
{
    std::lock_guard lock(g_mutex);
    if (!g_host || !*g_host)
        return false;
    if (g_count == g_hooks.size()) {
        PSP_WARN("hook '%s' not installed (hook table full)", name);
        return false;
    }

    vise_hook_desc_v1 desc{};
    desc.size = sizeof desc;
    desc.target_rva = rva;
    desc.detour = detour;
    desc.original = original;
    desc.expected = expected.data();
    desc.expected_len = static_cast<uint32_t>(expected.size());

    vise_handle_t handle{};
    const vise_status_t st = g_host->register_hook(&desc, &handle);
    if (st != VISE_OK) {
        PSP_WARN("hook '%s' not installed (status %d)", name, static_cast<int>(st));
        return false;
    }
    g_hooks[g_count++] = Entry{name, handle};
    PSP_INFO("hook '%s' installed", name);
    return true;
}

void hooks_remove_all() noexcept
{
    std::lock_guard lock(g_mutex);
    if (!g_host || !*g_host)
        return;
    while (g_count > 0) {
        Entry& e = g_hooks[--g_count];
        const vise_status_t st = g_host->unregister_hook(e.handle);
        if (st != VISE_OK)
            PSP_WARN("hook '%s' could not be removed now (status %d)", e.name, static_cast<int>(st));
        e = Entry{};
    }
}

} // namespace core
