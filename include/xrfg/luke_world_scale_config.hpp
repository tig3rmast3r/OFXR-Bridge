#pragma once
#include "xrfg/luke_pose_camera.hpp"
#include <Windows.h>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

namespace xrfg {
inline constexpr int kLukeRenderModeUnknown = -1;
inline constexpr int kLukeRenderModeLegacyAer = 6;
struct LukeGameCameraConfig {
    float world_scale{};
    LukeProducerCameraAxes axes{LukeProducerCameraAxes::view};
};
// The WorldScale-bearing section identifies the active Luke title. One REAL
// VR install can serve several titles (Uncharted: Legacy of Thieves keeps
// U4ATE and UTLL in one ini): their sections stand for the running title
// only while they agree on the whole camera contract.
// DOOM supplies right/down/forward rows; its entire input camera basis needs
// conversion to view right/up/back. KCD's native packet decoder exposes
// physical forward (-inverse-view Z), as in accepted OptiScaler V33011.
// Dead Space's verified original source also exposes physical forward:
// V680 F8 proves the scene camera must decode it back to the native view Z.
// Horizon retains V33018's physical-forward convention; other titles keep
// their later accepted view-row contracts. Indiana supplies native view rows
// directly, as proved by OptiScaler V30078 and the V700 captured clip history.
// GTA Enhanced GTAVE has the same native view-row contract: V679 captured
// original SL clip history matches it, while reflected native history does not.
// RDR2's native RAGE decoder already converts forward to view Z. Preserve that
// decoded axis in native history, just as the scene camera does.
inline LukeGameCameraConfig luke_game_camera_config_from_ini(
    const std::filesystem::path& ini) noexcept {
    wchar_t sections[32768]{};
    const DWORD length = GetPrivateProfileSectionNamesW(sections, 32768, ini.c_str());
    if (!length || length >= 32766) return {};
    LukeGameCameraConfig result{};
    bool found = false;
    for (const wchar_t* section = sections; *section;
         section += std::wcslen(section) + 1) {
        wchar_t value[64]{};
        const DWORD count = GetPrivateProfileStringW(section, L"WorldScale", L"",
            value, 64, ini.c_str());
        if (!count) continue;
        if (count >= 63) return {};
        wchar_t* end{};
        const float scale = std::wcstof(value, &end);
        if (end == value || *end != L'\0' || !std::isfinite(scale) ||
            scale < 0.2F || scale > 5.0F) return {};
        const auto axes = _wcsicmp(section, L"DOOMTDA") == 0
            ? LukeProducerCameraAxes::right_down_forward
            : ((_wcsicmp(section, L"HFW") == 0 || _wcsicmp(section, L"KCD2") == 0 ||
                _wcsicmp(section, L"DS2023") == 0)
                ? LukeProducerCameraAxes::physical_forward
                : ((_wcsicmp(section, L"INDY") == 0 || _wcsicmp(section, L"GTAVE") == 0 ||
                    _wcsicmp(section, L"RDR2") == 0)
                    ? LukeProducerCameraAxes::native_view_rows
                    : LukeProducerCameraAxes::view));
        if (found && (result.world_scale != scale || result.axes != axes)) return {};
        result.world_scale = scale;
        result.axes = axes;
        found = true;
    }
    return result;
}
inline float luke_world_scale_from_ini(const std::filesystem::path& ini) noexcept {
    return luke_game_camera_config_from_ini(ini).world_scale;
}
// Reads [RVR] RenderMode2 from Luke Ross's RealVR.ini directly (avoiding the
// Win32 profile cache so live changes from the mod overlay are seen at once).
// Enum in RealVR64.dll: 0=AER v2, 1=1/2 rate, 2=1/3 rate, 3=1/4 rate,
// 4=1/5 rate, 5=1/6 rate, 6=Legacy AER, 7=Mono.
inline int luke_render_mode_from_ini(const std::filesystem::path& ini) noexcept {
    try {
        if (ini.empty()) return kLukeRenderModeUnknown;
        std::ifstream file(ini);
        if (!file.is_open()) return kLukeRenderModeUnknown;
        const auto trim = [](std::string_view s) {
            while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
            while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
            return s;
        };
        const auto iequals = [](std::string_view a, std::string_view b) {
            if (a.size() != b.size()) return false;
            for (std::size_t i = 0; i < a.size(); ++i) {
                if (std::tolower(static_cast<unsigned char>(a[i])) !=
                    std::tolower(static_cast<unsigned char>(b[i]))) return false;
            }
            return true;
        };
        bool in_rvr = false;
        bool first_line = true;
        int result = kLukeRenderModeUnknown;
        std::string line;
        while (std::getline(file, line)) {
            std::string_view view(line);
            if (first_line) {
                first_line = false;
                if (view.size() >= 3 && static_cast<unsigned char>(view[0]) == 0xEF &&
                    static_cast<unsigned char>(view[1]) == 0xBB &&
                    static_cast<unsigned char>(view[2]) == 0xBF) {
                    view.remove_prefix(3);
                }
            }
            if (!view.empty() && view.back() == '\r') view.remove_suffix(1);
            view = trim(view);
            if (view.empty() || view.front() == ';' || view.front() == '#') continue;
            if (view.front() == '[') {
                const auto close = view.find(']');
                if (close == std::string_view::npos) {
                    in_rvr = false;
                    continue;
                }
                in_rvr = iequals(trim(view.substr(1, close - 1)), "RVR");
                continue;
            }
            if (!in_rvr) continue;
            const auto eq = view.find('=');
            if (eq == std::string_view::npos) continue;
            if (!iequals(trim(view.substr(0, eq)), "RenderMode2")) continue;
            auto val = view.substr(eq + 1);
            if (const auto comment = val.find_first_of(";#"); comment != std::string_view::npos)
                val = val.substr(0, comment);
            val = trim(val);
            if (val.empty()) {
                result = kLukeRenderModeUnknown;
                continue;
            }
            std::string owned(val);
            char* end{};
            const long parsed = std::strtol(owned.c_str(), &end, 10);
            if (end != owned.c_str() && *end == '\0' && parsed >= 0 && parsed <= 7)
                result = static_cast<int>(parsed);
            else
                result = kLukeRenderModeUnknown;
        }
        return result;
    } catch (...) {
        return kLukeRenderModeUnknown;
    }
}
} // namespace xrfg
