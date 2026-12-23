#include "core/ini.hpp"

#include <windows.h>

namespace core {

const std::wstring& ini_path() noexcept
{
    static const std::wstring s_path = [] {
        HMODULE self = nullptr;
        wchar_t path[MAX_PATH] = {};
        const DWORD n =
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                   GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&ini_path), &self)
                ? GetModuleFileNameW(self, path, MAX_PATH)
                : 0;
        return n == 0 || n >= MAX_PATH ? std::wstring{} : ini_path_for(path);
    }();
    return s_path;
}

} // namespace core
