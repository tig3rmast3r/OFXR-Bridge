#pragma once
// Hosted FP8 / INT8 Neural Rendering model catalog and asset discovery for OFXR-BRIDGE.
// Preset IDs match wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass v0.10.3.3.

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

namespace xrfg::neural_hosted {

inline constexpr uint32_t kPresetNgxDefault = 0;
inline constexpr uint32_t kPresetNgxOriginal = 1;
inline constexpr uint32_t kPresetNgxOptimized = 2;
inline constexpr uint32_t kPresetNgxC = 3;

inline constexpr uint32_t kPresetFp8Double = 23;       // fp8/fp8_set5 (FP8 2xPass-in-one)
inline constexpr uint32_t kPresetFp8Triple = 24;       // fp8/fp8_set6 (FP8 3xPass-in-one)
inline constexpr uint32_t kPresetInt8Original = 25;    // int8/int8_set1 (INT8 Original)
inline constexpr uint32_t kPresetInt8Double = 26;      // int8/int8_set2 (INT8 2xPass-in-one)
inline constexpr uint32_t kPresetInt8OriginalAlt = 27; // int8/int8_set3 (INT8 Original - Alt)
inline constexpr uint32_t kPresetInt8DoubleAlt = 28;   // int8/int8_set4 (INT8 2xPass-in-one - Alt)

struct ModelChoice {
    uint32_t id;
    const char* name;
    bool hosted;
    bool multi_pass_equivalent;
};

inline constexpr ModelChoice kModelChoices[] = {
    {kPresetNgxDefault,      "NVIDIA Default",           false, false},
    {kPresetNgxOriginal,     "NVIDIA Original (A)",      false, false},
    {kPresetNgxOptimized,    "NVIDIA Optimized (B)",     false, false},
    {kPresetNgxC,            "NVIDIA C",                 false, false},
    {kPresetFp8Double,       "FP8 2xPass-in-one",        true,  true},
    {kPresetFp8Triple,       "FP8 3xPass-in-one",        true,  true},
    {kPresetInt8Original,    "INT8 Original",            true,  false},
    {kPresetInt8Double,      "INT8 2xPass-in-one",       true,  true},
    {kPresetInt8OriginalAlt, "INT8 Original (Alt)",      true,  false},
    {kPresetInt8DoubleAlt,   "INT8 2xPass-in-one (Alt)", true,  true},
};

inline constexpr bool is_ngx_preset(uint32_t preset) noexcept {
    return preset <= kPresetNgxC;
}

inline constexpr bool is_hosted_fp8(uint32_t preset) noexcept {
    return preset == kPresetFp8Double || preset == kPresetFp8Triple;
}

inline constexpr bool is_hosted_int8(uint32_t preset) noexcept {
    return preset >= kPresetInt8Original && preset <= kPresetInt8DoubleAlt;
}

inline constexpr bool is_hosted_preset(uint32_t preset) noexcept {
    return is_hosted_fp8(preset) || is_hosted_int8(preset);
}

inline constexpr bool is_pass_in_one(uint32_t preset) noexcept {
    return preset == kPresetFp8Double || preset == kPresetFp8Triple ||
           preset == kPresetInt8Double || preset == kPresetInt8DoubleAlt;
}

inline constexpr bool is_valid_preset(uint32_t preset) noexcept {
    return is_ngx_preset(preset) || is_hosted_preset(preset);
}

inline constexpr int sanitize_preset(int preset) noexcept {
    if (preset < 0) return static_cast<int>(kPresetNgxDefault);
    const auto u = static_cast<uint32_t>(preset);
    return is_valid_preset(u) ? preset : static_cast<int>(kPresetNgxDefault);
}

inline constexpr unsigned hosted_set_number(uint32_t preset) noexcept {
    if (preset == kPresetFp8Double) return 5u;
    if (preset == kPresetFp8Triple) return 6u;
    if (is_hosted_int8(preset)) return static_cast<unsigned>(preset - kPresetInt8Original + 1u);
    return 0u;
}

inline const char* preset_name(uint32_t preset) noexcept {
    for (const auto& choice : kModelChoices) {
        if (choice.id == preset) return choice.name;
    }
    return "NVIDIA Default";
}

inline std::filesystem::path local_appdata_ofxr_dir() {
    wchar_t* env = nullptr;
    size_t len = 0;
    if (_wdupenv_s(&env, &len, L"LOCALAPPDATA") == 0 && env && *env) {
        std::filesystem::path dir = std::filesystem::path(env) / L"ofxr-bridge";
        free(env);
        return dir;
    }
    if (env) free(env);
    return {};
}

inline std::filesystem::path default_appdata_models_root() {
    const auto base = local_appdata_ofxr_dir();
    return base.empty() ? std::filesystem::path{} : (base / L"nvfp4");
}

inline std::optional<std::filesystem::path> read_staged_models_hint() {
    const auto base = local_appdata_ofxr_dir();
    if (base.empty()) return std::nullopt;
    const auto hint_file = base / L"nvfp4_path.txt";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(hint_file, ec)) return std::nullopt;
    std::ifstream in(hint_file, std::ios::binary);
    std::string line;
    if (!std::getline(in, line)) return std::nullopt;
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' '))
        line.pop_back();
    if (line.empty()) return std::nullopt;
    std::filesystem::path path(
        reinterpret_cast<const char8_t*>(line.data()),
        reinterpret_cast<const char8_t*>(line.data() + line.size()));
    if (std::filesystem::is_directory(path, ec)) return path;
    return std::nullopt;
}

inline bool assets_folder_has_preset(const std::filesystem::path& assets_root, uint32_t preset) {
    if (assets_root.empty() || !is_hosted_preset(preset)) return false;
    const unsigned set = hosted_set_number(preset);
    if (set == 0) return false;
    std::error_code ec;
    const std::filesystem::path sub = is_hosted_fp8(preset) ? (assets_root / L"fp8") : (assets_root / L"int8");
    const std::filesystem::path plan = sub / (is_hosted_fp8(preset) ? L"modelA_fp8.plan" : L"modelA_i8.plan");
    const std::string stem = (is_hosted_fp8(preset) ? "fp8_set" : "int8_set") + std::to_string(set);
    const std::filesystem::path txt = sub / (stem + ".txt");
    const std::filesystem::path bin = sub / (stem + ".bin");
    return std::filesystem::is_regular_file(plan, ec) &&
           std::filesystem::is_regular_file(txt, ec) &&
           std::filesystem::is_regular_file(bin, ec);
}

inline std::vector<std::filesystem::path> candidate_assets_roots(
    const std::filesystem::path& dll_dir,
    const std::filesystem::path& exe_dir) {
    std::vector<std::filesystem::path> roots;
    auto push_unique = [&](const std::filesystem::path& p) {
        if (p.empty()) return;
        for (const auto& existing : roots) {
            if (existing == p) return;
        }
        roots.push_back(p);
    };
    push_unique(default_appdata_models_root());
    if (auto hint = read_staged_models_hint()) push_unique(*hint);
    if (!dll_dir.empty()) {
        push_unique(dll_dir / L"nvfp4");
        push_unique(dll_dir / L"ofxr" / L"nvfp4");
    }
    if (!exe_dir.empty()) {
        push_unique(exe_dir / L"OptiScaler" / L"nvfp4");
        push_unique(exe_dir / L"nvfp4");
    }
    return roots;
}

inline std::optional<std::filesystem::path> find_assets_root_for_preset(
    uint32_t preset,
    const std::filesystem::path& dll_dir,
    const std::filesystem::path& exe_dir) {
    if (!is_hosted_preset(preset)) return std::nullopt;
    for (const auto& root : candidate_assets_roots(dll_dir, exe_dir)) {
        if (assets_folder_has_preset(root, preset)) return root;
    }
    return std::nullopt;
}

} // namespace xrfg::neural_hosted
