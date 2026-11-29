#pragma once

#include <array>
#include <cstdint>
#include <cwchar>

namespace xrfg::realvr_aspect {

enum class AspectTarget { unsupported, ratio_preset, kcd2_mode_list, spiderman_resize, manual_config, native_match };

struct Title {
    const wchar_t* executable;
    const char* name;
    AspectTarget target;
};

inline constexpr std::array titles{
    Title{L"CrimsonDesert.exe", "Crimson Desert", AspectTarget::manual_config},
    Title{L"Dead Space.exe", "Dead Space", AspectTarget::native_match},
    Title{L"DOOMTheDarkAges.exe", "DOOM: The Dark Ages", AspectTarget::ratio_preset},
    Title{L"GhostOfTsushima.exe", "Ghost of Tsushima", AspectTarget::ratio_preset},
    Title{L"HorizonForbiddenWest.exe", "Horizon Forbidden West", AspectTarget::ratio_preset},
    Title{L"TheGreatCircle.exe", "Indiana Jones and the Great Circle", AspectTarget::ratio_preset},
    Title{L"KingdomCome.exe", "Kingdom Come: Deliverance II", AspectTarget::kcd2_mode_list},
    Title{L"Spider-Man.exe", "Marvel's Spider-Man Remastered", AspectTarget::spiderman_resize},
    Title{L"Outlaws.exe", "Star Wars Outlaws", AspectTarget::ratio_preset},
    Title{L"Outlaws_Plus.exe", "Star Wars Outlaws (Plus)", AspectTarget::ratio_preset},
};

inline constexpr char supported_release[] = "Early Access 2611.27.2 (2611.27.2.5768)";
inline constexpr std::uint64_t supported_file_version =
    (std::uint64_t{2611} << 48) | (std::uint64_t{27} << 32) | (std::uint64_t{2} << 16) | 5768;

inline constexpr bool automatic_fix(AspectTarget target) noexcept {
    return target == AspectTarget::ratio_preset || target == AspectTarget::kcd2_mode_list ||
        target == AspectTarget::spiderman_resize;
}

inline const Title* title_for_executable(const wchar_t* name) noexcept {
    if (!name) return nullptr;
    if (_wcsicmp(name, L"DeadSpace.exe") == 0) name = L"Dead Space.exe";
    for (const auto& title : titles) {
        if (_wcsicmp(name, title.executable) == 0) return &title;
    }
    return nullptr;
}

inline AspectTarget target_for_executable(const wchar_t* name) noexcept {
    const auto* title = title_for_executable(name);
    return title ? title->target : AspectTarget::unsupported;
}

} // namespace xrfg::realvr_aspect
