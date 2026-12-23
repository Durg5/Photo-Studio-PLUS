// Offline check of where the settings file is looked for (core/ini.hpp). Build by hand:
//   cl /std:c++20 /EHsc /W4 /I src tests/ini_test.cpp
#include "core/ini.hpp"

#include <cstdio>

int main()
{
    int bad = 0;
    const auto check = [&](const wchar_t* module, const wchar_t* want) {
        const std::wstring got = core::ini_path_for(module);
        if (got != want) {
            ++bad;
            std::printf("FAIL %ls -> %ls, expected %ls\n", module, got.c_str(), want);
        }
    };
    check(L"C:\\run\\plugins\\PhotoStudioPlus.asi", L"C:\\run\\plugins\\PhotoStudioPlus.ini");
    check(L"C:\\run\\plugins\\.vise-hot\\PhotoStudioPlus.1.29152.asi",
          L"C:\\run\\plugins\\PhotoStudioPlus.ini");
    check(L"C:/run/plugins/.vise-hot/PhotoStudioPlus.4.7.asi", L"C:/run/plugins/PhotoStudioPlus.ini");
    check(L"C:\\my.games\\plugins\\Renamed", L"C:\\my.games\\plugins\\Renamed.ini");
    check(L"PhotoStudioPlus.asi", L"PhotoStudioPlus.ini");
    std::puts(bad ? "FAILED" : "all passed");
    return bad != 0;
}
