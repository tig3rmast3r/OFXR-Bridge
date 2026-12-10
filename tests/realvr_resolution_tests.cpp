#include "xrfg/autonomous_control.hpp"
#include "realvr_headset_aspect.hpp"
#include "realvr_resolution_observer.hpp"

#include <cmath>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace aspect = xrfg::realvr_aspect;
namespace lr = xrfg::realvr_resolution;
using namespace std::chrono_literals;

void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

lr::Report sample() {
    lr::Report report;
    report.launch = 1;
    report.supported = true;
    report.version = aspect::supported_file_version;
    report.headset.id = 1;
    report.headset.recommended.fill({3196, 2728});
    constexpr float vertical = 2528.F / 2960;
    report.headset.fov.fill({-1, 1, -vertical, vertical});
    report.submitted_fov = report.headset.fov;
    report.source = {2960, 2960};
    report.submitted.fill({2960, 2528});
    return report;
}

void projections() {
    auto report = sample();
    auto comparison = lr::compare(report);
    require(comparison && comparison->equivalent == lr::Size{2960, 2528} &&
        comparison->visible == comparison->fixed_visible && comparison->fixed_wasted_percent == 0,
        "centered MeganeX crop keeps the visible pixels and removes vertical waste");
    report.source = {3200, 2736};
    report.submitted.fill({3200, 2732});
    report.headset.fov.fill({-1., 1., -2732.F/3200, 2732.F/3200});
    report.submitted_fov = report.headset.fov;
    comparison = lr::compare(report);
    require(comparison && comparison->wasted_percent < .15, "native Dead Space aspect is essentially optimal");

    report.source = {3088, 3088};
    report.headset.fov = {{{-1.43F, 1.02F, -.984F, .984F}, {-1.02F, 1.43F, -.984F, .984F}}};
    report.submitted_fov = report.headset.fov;
    report.submitted.fill({2644, 2124});
    comparison = lr::compare(report);
    require(comparison && comparison->equivalent.width > 3000 &&
        comparison->equivalent.height < 2200 && comparison->fixed_wasted_percent > 10 &&
        comparison->fixed_visible[0].width >= 2644 && comparison->fixed_visible[1].height >= 2124,
        "off-axis eye geometry retains the extra render width and preserves each eye");

    report = sample();
    report.luke_fov.fill({-.9F, .9F, -.7F, .7F});
    report.submitted_fov.fill({-1.1F, 1.1F, -.9F, .9F});
    comparison = lr::compare(report);
    require(comparison && comparison->adjusted_fov && comparison->visible[0].width < 2960 &&
        comparison->visible[0].height < 2528 &&
        comparison->fixed_visible[0].width >= comparison->visible[0].width,
        "applied HFOV/VFOV and the runtime crop both enter the estimates");
    const auto* doom = aspect::title_for_executable(L"DOOMTheDarkAges.exe");
    require(doom && lr::can_enable(*doom, report), "supported title with data can apply");
    report.version -= 1;
    require(!lr::can_enable(*doom, report), "mismatched file version disables the fix");
    require(!aspect::title_for_executable(L"GTA5_Enhanced.exe"), "GTAVE is outside the scope");
    require(!lr::can_enable(*aspect::title_for_executable(L"CrimsonDesert.exe"), sample()) &&
        !lr::can_enable(*aspect::title_for_executable(L"Dead Space.exe"), sample()),
        "manual and native titles have information only");
}

void observation(const std::filesystem::path& root) {
    const auto& title = *aspect::title_for_executable(L"KingdomCome.exe");
    const auto log = root / L"RealVR64.log";
    const auto record = [](const std::filesystem::path& file, const char* entry) {
        std::ofstream output(file, std::ios::app);
        output << entry;
        require(bool(output), "fixture log write");
    };
    constexpr auto fov =
        "Reported left  eye FOV: U = 0.8, D = 0.8, L = 1.0, R = 1.0\r\n"
        "Reported right eye FOV: U = 0.8, D = 0.8, L = 1.0, R = 1.0\r\n"
        "Using left  eye FOV: U = 0.8, D = 0.8, L = 1.0, R = 1.0\r\n"
        "Using right eye FOV: U = 0.8, D = 0.8, L = 1.0, R = 1.0\r\n";
    const auto first = lr::read_log_geometry(std::string("Calling AttachVk with initial size 2960x2960\r\n") +
        fov + "Calling AttachVk with initial size 4800x");
    require(first.source == lr::Size{2960,2960} && first.fov[1].valid() &&
        first.reported_fov[0].valid(), "Vulkan attach and FOV parse ignores an incomplete line");
    record(log, "Calling AttachD3D with initial size 2960x2960\r\n");
    record(log, fov);
    auto expected = sample();
    lr::Report initial;
    initial.launch = 1;
    initial.supported = true;
    initial.version = aspect::supported_file_version;
    initial.headset.id = expected.headset.id;
    initial.headset.recommended = expected.headset.recommended;
    std::array<XrCompositionLayerProjectionView,2> eyes{};
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    projection.viewCount = 2;
    projection.views = eyes.data();
    const auto header = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);
    XrFrameEndInfo frame{XR_TYPE_FRAME_END_INFO};
    frame.layerCount = 1;
    frame.layers = &header;
    for (auto& eye : eyes) {
        eye.fov = {-std::atan(1.F), std::atan(1.F), std::atan(.8F), -std::atan(.8F)};
        eye.subImage.imageRect.extent = {2960, 2368};
    }
    {
        lr::Observer observer(title, root / title.executable, initial);
        const auto wait_for = [&](lr::Size source, lr::Size submitted) {
            const auto end = std::chrono::steady_clock::now() + 3s;
            while (std::chrono::steady_clock::now() < end) {
                observer.observe_frame(&frame);
                const auto got = lr::load(title);
                if (got.source == source && got.submitted[0] == submitted && lr::can_enable(title, got)) return true;
                std::this_thread::sleep_for(30ms);
            }
            return false;
        };
        require(wait_for({2960,2960}, {2960,2368}), "first complete render unlocks the profile");
        record(log, "Calling AttachD3D with initial size 3200x2560\r\n");
        record(log, fov);
        for (auto& eye : eyes) eye.subImage.imageRect.extent = {3200, 2560};
        require(wait_for({3200,2560}, {3200,2560}), "live resize persists the new render and eye rectangle");
    }
    expected = lr::load(title);
    require(expected.source == lr::Size{3200,2560}, "last live measurement survives VR session teardown");
    auto other = sample();
    other.launch = 2;
    other.headset.id = 2;
    other.headset.recommended.fill({2048, 2288});
    require(lr::save(title, other) && lr::save(title, expected) &&
        lr::latest_headset() == other.headset && !lr::same_headset(expected.headset, other.headset),
        "later headset replaces the saved recommendation and stale session data cannot overwrite it");
}

int wmain(int argc, wchar_t** argv) {
    try {
        if (argc == 3 && std::wcscmp(argv[1], L"--installed") == 0) {
            const auto module = LoadLibraryExW(argv[2], nullptr, DONT_RESOLVE_DLL_REFERENCES);
            require(module && aspect::compatible_image(module) &&
                aspect::file_version(module) == aspect::supported_file_version, "installed Early Access image identity");
            require(aspect::apply(aspect::AspectTarget::unsupported, 2960, 2528) == aspect::PresetResult::wrong_image,
                "no patch on a title outside the allowlist");
            FreeLibrary(module);
            return 0;
        }
        projections();
        wchar_t temp[MAX_PATH]{}, path[MAX_PATH]{};
        require(GetTempPathW(MAX_PATH, temp) && GetTempFileNameW(temp, L"ofr", 0, path), "temporary fixture path");
        require(DeleteFileW(path) && CreateDirectoryW(path, nullptr), "temporary fixture directory");
        struct Cleanup {
            std::filesystem::path path;
            ~Cleanup() {
                std::error_code ignored;
                std::filesystem::remove(path / L"RealVR64.log", ignored);
                std::filesystem::remove(path / L"lr-resolution.ini", ignored);
                std::filesystem::remove(path, ignored);
            }
        } cleanup{path};
        SetEnvironmentVariableW(L"OFXR_BRIDGE_PROFILE_DIR", path);
        observation(cleanup.path);
        std::cout << "LR resolution geometry, lens offset, applied FOV, version and live refresh passed\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
