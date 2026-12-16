#include "xrfg/nr_hosted_models.hpp"
#include "xrfg/autonomous_control.hpp"
#include "NrHost.h"
#include "NrHostPlan.h"

#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {
int checks = 0;
void require(bool condition, const char* message) {
    ++checks;
    if (!condition) throw std::runtime_error(message);
}

void touch_file(const std::filesystem::path& path, const char* content = "test") {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out << content;
}
} // namespace

int main() {
    try {
        using namespace xrfg::neural_hosted;

        // 1. Preset classification and sanitization
        for (uint32_t p = 0; p <= 3; ++p) {
            require(is_ngx_preset(p), "0..3 are NGX presets");
            require(!is_hosted_preset(p), "0..3 are not hosted presets");
            require(is_valid_preset(p), "0..3 are valid presets");
            require(sanitize_preset(static_cast<int>(p)) == static_cast<int>(p), "0..3 survive sanitize");
            require(hosted_set_number(p) == 0u, "NGX preset has no hosted set");
        }
        for (uint32_t p : {23u, 24u}) {
            require(is_hosted_fp8(p), "23/24 are hosted FP8");
            require(is_hosted_preset(p), "23/24 are hosted");
            require(is_pass_in_one(p), "23/24 are pass-in-one");
            require(sanitize_preset(static_cast<int>(p)) == static_cast<int>(p), "23/24 survive sanitize");
        }
        require(hosted_set_number(23) == 5u, "FP8 2xPass-in-one maps to fp8_set5");
        require(hosted_set_number(24) == 6u, "FP8 3xPass-in-one maps to fp8_set6");
        for (uint32_t p = 25; p <= 28; ++p) {
            require(is_hosted_int8(p), "25..28 are hosted INT8");
            require(is_hosted_preset(p), "25..28 are hosted");
            require(hosted_set_number(p) == (p - 24u), "INT8 presets map to int8_set1..4");
            require(sanitize_preset(static_cast<int>(p)) == static_cast<int>(p), "25..28 survive sanitize");
        }
        require(!is_pass_in_one(25) && is_pass_in_one(26), "INT8 Original is not pass-in-one; 2x is");
        require(!is_pass_in_one(27) && is_pass_in_one(28), "INT8 Alt Original is not pass-in-one; 2x Alt is");
        for (int bad : {-1, 4, 15, 22, 29, 999}) {
            require(sanitize_preset(bad) == 0, "unsupported presets sanitize to NVIDIA Default (0)");
        }

        // 2. autonomous::sanitize keeps hosted presets intact
        xrfg::autonomous::Settings s{};
        s.nr_preset = 23;
        s.nr_pass2_preset = 26;
        auto sanitized = xrfg::autonomous::sanitize(s);
        require(sanitized.nr_preset == 23, "autonomous::sanitize preserves nr_preset=23");
        require(sanitized.nr_pass2_preset == 26, "autonomous::sanitize preserves nr_pass2_preset=26");
        s.nr_preset = 17;
        sanitized = xrfg::autonomous::sanitize(s);
        require(sanitized.nr_preset == 0, "autonomous::sanitize resets invalid nr_preset to 0");

        // 3. Asset discovery in temp folder
        const auto tmp = std::filesystem::temp_directory_path() / L"ofxr_nr_hosted_test_assets";
        std::error_code ec;
        std::filesystem::remove_all(tmp, ec);
        const auto fake_dll_dir = tmp / L"dll";
        const auto fake_exe_dir = tmp / L"game";
        const auto fp8_dir = fake_exe_dir / L"OptiScaler" / L"nvfp4" / L"fp8";
        require(!assets_folder_has_preset(fake_exe_dir / L"OptiScaler" / L"nvfp4", 23),
                "missing files must not report preset present");
        touch_file(fp8_dir / L"modelA_fp8.plan");
        touch_file(fp8_dir / L"fp8_set5.txt");
        touch_file(fp8_dir / L"fp8_set5.bin");
        require(assets_folder_has_preset(fake_exe_dir / L"OptiScaler" / L"nvfp4", 23),
                "complete fp8_set5 reports present");
        require(!assets_folder_has_preset(fake_exe_dir / L"OptiScaler" / L"nvfp4", 24),
                "missing fp8_set6 still reports absent");
        const auto found = find_assets_root_for_preset(23, fake_dll_dir, fake_exe_dir);
        require(found.has_value(), "find_assets_root_for_preset locates OptiScaler/nvfp4");

        // 4. NrHost options & Geometry math
        const auto fp8_opts = NrHost::Fp8Options(fp8_dir);
        require(fp8_opts.enabled && fp8_opts.recordsName == "fp8_set" && fp8_opts.callerTracksGpuLifetime,
                "Fp8Options sets expected plan/records/lifetime");
        const auto int8_opts = NrHost::Int8Options(tmp / L"int8");
        require(int8_opts.enabled && int8_opts.recordsName == "int8_set" && int8_opts.callerTracksGpuLifetime,
                "Int8Options sets expected plan/records/lifetime");
        const NrHostPlan::Geometry geo(1920, 1080);
        require(geo.We >= 1920 && geo.He >= 1080 && geo.tokens > 0 && geo.T > 0,
                "NrHostPlan::Geometry computes valid aligned extents");

        std::filesystem::remove_all(tmp, ec);
        std::cout << "PASS xrfg_neural_hosted_models_tests (" << checks << " checks)\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL xrfg_neural_hosted_models_tests: " << e.what() << "\n";
        return 1;
    }
}
