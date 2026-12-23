#pragma once

#include <string>

namespace core {

// The settings file for a plugin loaded from `module`: same folder and name, ending in .ini.
// A runner that watches its plugin folder loads a renamed copy from a subfolder of it
// (.vise-hot); the settings then still belong to the original, one folder up.
inline std::wstring ini_path_for(const std::wstring& module)
{
    const size_t slash = module.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        const std::wstring folder = module.substr(0, slash);
        const size_t up = folder.find_last_of(L"\\/");
        if (up != std::wstring::npos && folder.substr(up + 1) == L".vise-hot")
            return folder.substr(0, up + 1) + L"PhotoStudioPlus.ini";
    }
    const size_t dot = module.find_last_of(L'.');
    const bool has_ext = dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash);
    return (has_ext ? module.substr(0, dot) : module) + L".ini";
}

// This plugin's settings file (it need not exist); empty when the path cannot be found out.
const std::wstring& ini_path() noexcept;

} // namespace core
