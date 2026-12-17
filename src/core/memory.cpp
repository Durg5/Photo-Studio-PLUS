#include "core/memory.hpp"

#include <windows.h>

namespace core {

namespace {

// Kept free of C++ objects so __try is allowed in this frame, and never inlined: when this
// body is folded into its caller the __try range can lose its handler registration and the
// fault escapes (seen as a crash whose stack showed guarded_copy and memmove with no
// handler between them). The guard is the whole point of this function; it must survive
// optimization intact.
__declspec(noinline) bool seh_copy(void* dst, const void* src, size_t size) noexcept
{
    __try {
        std::memcpy(dst, src, size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

} // namespace

// Highest user-mode address on x64 Windows. Anything above (kernel or non-canonical) can
// never be read; rejecting it up front avoids raising an exception for it at all, which
// matters on hot game threads (2026-12-16 22:20: a flood of first-chance faults reading
// 0xFFFFFFFFFFFFFFFF right before the game closed).
constexpr uintptr_t kUserMax = 0x7FFF'FFFE'FFFF;

static bool plausible(uintptr_t address, size_t size) noexcept
{
    return address >= 0x10000 && size != 0 && address <= kUserMax && size <= kUserMax - address;
}

bool guarded_copy(void* dst, uintptr_t address, size_t size) noexcept
{
    if (!plausible(address, size))
        return false;
    return seh_copy(dst, reinterpret_cast<const void*>(address), size);
}

bool guarded_store(uintptr_t address, const void* src, size_t size) noexcept
{
    if (!plausible(address, size))
        return false;
    return seh_copy(reinterpret_cast<void*>(address), src, size);
}

bool write_protected(uintptr_t address, std::span<const uint8_t> bytes) noexcept
{
    if (address < 0x10000 || bytes.empty())
        return false;
    void* target = reinterpret_cast<void*>(address);
    DWORD old = 0;
    if (!VirtualProtect(target, bytes.size(), PAGE_EXECUTE_READWRITE, &old))
        return false;
    const bool ok = seh_copy(target, bytes.data(), bytes.size());
    DWORD ignored = 0;
    VirtualProtect(target, bytes.size(), old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), target, bytes.size());
    return ok;
}

} // namespace core
