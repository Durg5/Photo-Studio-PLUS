#include "core/restore.hpp"

#include "core/log.hpp"
#include "core/memory.hpp"

#include <algorithm>
#include <mutex>
#include <string>
#include <vector>

namespace core {
namespace {

struct Item {
    std::string key;
    Undo undo;
};

std::mutex g_mutex;
std::vector<Item> g_items;

void run(Item& item) noexcept
{
    try {
        if (item.undo)
            item.undo();
    } catch (...) {
        PSP_ERROR("restore '%s' threw; state may be left changed", item.key.c_str());
    }
}

} // namespace

void ledger_remember(std::string_view key, Undo undo)
{
    std::lock_guard lock(g_mutex);
    const auto it = std::find_if(g_items.begin(), g_items.end(),
                                 [&](const Item& i) { return i.key == key; });
    if (it == g_items.end())
        g_items.push_back(Item{std::string(key), std::move(undo)});
}

bool ledger_restore(std::string_view key)
{
    Item item;
    {
        std::lock_guard lock(g_mutex);
        const auto it = std::find_if(g_items.begin(), g_items.end(),
                                     [&](const Item& i) { return i.key == key; });
        if (it == g_items.end())
            return false;
        item = std::move(*it);
        g_items.erase(it);
    }
    run(item);
    return true;
}

size_t ledger_restore_all()
{
    std::vector<Item> items;
    {
        std::lock_guard lock(g_mutex);
        items.swap(g_items);
    }
    for (auto it = items.rbegin(); it != items.rend(); ++it)
        run(*it);
    if (!items.empty())
        PSP_INFO("restored %zu changed state item(s)", items.size());
    return items.size();
}

size_t ledger_size() noexcept
{
    std::lock_guard lock(g_mutex);
    return g_items.size();
}

bool patch_bytes(std::string_view key, uintptr_t address, std::span<const uint8_t> expected,
                 std::span<const uint8_t> replacement)
{
    if (expected.size() != replacement.size() || expected.empty() || expected.size() > 32)
        return false;
    uint8_t current[32]{};
    if (!guarded_copy(current, address, expected.size()))
        return false;
    if (!std::equal(expected.begin(), expected.end(), current)) {
        PSP_WARN("patch '%.*s': bytes differ from expected; not patched",
                 static_cast<int>(key.size()), key.data());
        return false;
    }
    if (!write_protected(address, replacement))
        return false;
    std::vector<uint8_t> original(expected.begin(), expected.end());
    ledger_remember(key, [address, original = std::move(original)] {
        write_protected(address, original);
    });
    return true;
}

} // namespace core
