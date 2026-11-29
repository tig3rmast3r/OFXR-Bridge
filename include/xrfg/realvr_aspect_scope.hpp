#pragma once

#include <cwchar>

namespace xrfg::realvr_aspect {

enum class AspectTarget { unsupported, ratio_preset, kcd2_mode_list, spiderman_resize, gtave_mode_list };

inline constexpr bool adds_display_mode(AspectTarget target) noexcept {
    return target == AspectTarget::kcd2_mode_list || target == AspectTarget::gtave_mode_list;
}

inline AspectTarget target_for_executable(const wchar_t* name) noexcept {
    if (!name) return AspectTarget::unsupported;
    if (_wcsicmp(name, L"KingdomCome.exe") == 0) return AspectTarget::kcd2_mode_list;
    if (_wcsicmp(name, L"GTA5_Enhanced.exe") == 0) return AspectTarget::gtave_mode_list;
    if (_wcsicmp(name, L"Spider-Man.exe") == 0) return AspectTarget::spiderman_resize;
    constexpr const wchar_t* executables[] = {
        L"DOOMTheDarkAges.exe",
        L"GhostOfTsushima.exe",
        L"HorizonForbiddenWest.exe",
        L"TheGreatCircle.exe",
        L"Outlaws.exe",
        L"Outlaws_Plus.exe",
    };
    for (const auto* executable : executables) {
        if (_wcsicmp(name, executable) == 0) return AspectTarget::ratio_preset;
    }
    return AspectTarget::unsupported;
}

} // namespace xrfg::realvr_aspect
