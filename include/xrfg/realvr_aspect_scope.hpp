#pragma once

#include <cwchar>

namespace xrfg::realvr_aspect {

inline bool supported_executable(const wchar_t* name) noexcept {
    return name && (_wcsicmp(name, L"DOOMTheDarkAges.exe") == 0 ||
                    _wcsicmp(name, L"GhostOfTsushima.exe") == 0);
}

} // namespace xrfg::realvr_aspect
