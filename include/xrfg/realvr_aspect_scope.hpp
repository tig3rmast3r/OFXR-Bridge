#pragma once

#include <cwchar>

namespace xrfg::realvr_aspect {

inline bool supported_executable(const wchar_t* name) noexcept {
    if (!name) return false;
    constexpr const wchar_t* executables[] = {
        L"DOOMTheDarkAges.exe",
        L"GhostOfTsushima.exe",
        L"Spider-Man.exe",
        L"HorizonForbiddenWest.exe",
        L"TheGreatCircle.exe",
        L"Outlaws.exe",
        L"Outlaws_Plus.exe",
    };
    for (const auto* executable : executables) {
        if (_wcsicmp(name, executable) == 0) return true;
    }
    return false;
}

} // namespace xrfg::realvr_aspect
