#pragma once

// Restore ledger: every change the studio makes to game state registers how to
// undo it, under a key. Re-registering a key keeps the FIRST undo (the state
// from before the studio touched it). restore_all() runs the undos newest
// first; it is called when photo mode closes and on plugin shutdown.
//
// Undos that call natives must run on the script fiber: call restore_all()
// from there. Byte patches are safe from any thread.

#include <cstdint>
#include <functional>
#include <span>
#include <string_view>

namespace core {

using Undo = std::function<void()>;

// Records `undo` under `key` unless the key is already recorded.
void ledger_remember(std::string_view key, Undo undo);

// Runs and drops the undo for `key`. False if the key is not recorded.
bool ledger_restore(std::string_view key);

// Runs and drops every undo, newest first. Returns how many ran.
size_t ledger_restore_all();

size_t ledger_size() noexcept;

// Patches code/rodata at `address` (whose current bytes must equal `expected`)
// with `replacement`, and records the undo under `key`. Same length required.
bool patch_bytes(std::string_view key, uintptr_t address, std::span<const uint8_t> expected,
                 std::span<const uint8_t> replacement);

} // namespace core
