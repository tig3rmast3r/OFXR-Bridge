#include "xrfg/realvr_resolution.hpp"
#include "xrfg/autonomous_control.hpp"

#include <windows.h>
#include <algorithm>
#include <charconv>
#include <cmath>
#include <iomanip>
#include <locale>
#include <mutex>
#include <sstream>

namespace xrfg::realvr_resolution {

bool Size::valid() const noexcept {
    return width > 0 && height > 0 && width <= 32768 && height <= 32768;
}

bool Bounds::valid() const noexcept {
    return left < right && down < up && std::max({std::abs(left), std::abs(right),
        std::abs(down), std::abs(up)}) < 32.F;
}

bool same_headset(const Headset& a, const Headset& b) noexcept {
    return a.id && a.id == b.id && a.recommended == b.recommended;
}

namespace {
struct Span { double x{}, y{}; };

Span overlap(Bounds visible, Bounds submitted) noexcept {
    return {std::clamp((std::min(visible.right, submitted.right) - std::max(visible.left, submitted.left)) /
                double(submitted.right - submitted.left), 0., 1.),
            std::clamp((std::min(visible.up, submitted.up) - std::max(visible.down, submitted.down)) /
                double(submitted.up - submitted.down), 0., 1.)};
}

Size visible_size(Size size, Span fraction) noexcept {
    return {static_cast<unsigned>(std::lround(size.width * fraction.x)),
            static_cast<unsigned>(std::lround(size.height * fraction.y))};
}

double waste(Size source, const std::array<Size, 2>& visible) noexcept {
    return std::clamp(100. * (1. - (visible[0].pixels() + visible[1].pixels()) /
        (2. * source.pixels())), 0., 100.);
}
}

std::optional<Comparison> compare(const Report& report) noexcept {
    if (!report.source.valid()) return std::nullopt;
    Comparison result;
    std::array<Span, 2> fov_span{}, fraction{};
    double extent_x{}, extent_y{}, density{};
    for (std::size_t i = 0; i < 2; ++i) {
        const auto size = report.submitted[i];
        const auto headset = report.headset.fov[i];
        const auto submitted = report.submitted_fov[i];
        if (!size.valid() || !headset.valid() || !submitted.valid() ||
            size.width > report.source.width || size.height > report.source.height) return std::nullopt;
        const auto used = report.luke_fov[i].valid() ? report.luke_fov[i] : submitted;
        auto differs = [](Bounds a, Bounds b) {
            return std::max({std::abs(a.left-b.left), std::abs(a.right-b.right),
                std::abs(a.down-b.down), std::abs(a.up-b.up)}) > .01F;
        };
        result.adjusted_fov |= differs(used, headset) || differs(submitted, headset);
        fraction[i] = overlap(headset, submitted);
        result.visible[i] = visible_size(size, fraction[i]);
        if (!result.visible[i].valid()) return std::nullopt;
        // One centered render must reach the farthest off-axis ray of either
        // eye. Each eye only samples its own interval from that render.
        extent_x = std::max({extent_x, 2. * std::abs(used.left), 2. * std::abs(used.right)});
        extent_y = std::max({extent_y, 2. * std::abs(used.down), 2. * std::abs(used.up)});
        fov_span[i] = {used.right - used.left, used.up - used.down};
        density = std::max({density, size.width / fov_span[i].x, size.height / fov_span[i].y});
    }
    result.wasted_percent = waste(report.source, result.visible);
    result.equivalent = report.source;
    result.fixed_visible = result.visible;
    result.fixed_wasted_percent = result.wasted_percent;

    const auto aligned = [](double extent) -> unsigned {
        return extent > 0 && extent <= 32768 ? unsigned(std::ceil((extent - .0001) / 4.) * 4.) : 0;
    };
    const Size candidate{aligned(extent_x * density), aligned(extent_y * density)};
    if (!candidate.valid() || candidate.pixels() >= report.source.pixels()) return result;
    const double fitted_density = std::min(candidate.width / extent_x, candidate.height / extent_y);
    result.equivalent = candidate;
    for (std::size_t i = 0; i < 2; ++i) {
        const Size eye{
            std::min(candidate.width, unsigned(std::lround(fov_span[i].x * fitted_density))),
            std::min(candidate.height, unsigned(std::lround(fov_span[i].y * fitted_density)))};
        result.fixed_visible[i] = visible_size(eye, fraction[i]);
    }
    result.fixed_wasted_percent = waste(candidate, result.fixed_visible);
    return result;
}

bool can_enable(const realvr_aspect::Title& title, const Report& report) noexcept {
    return realvr_aspect::automatic_fix(title.target) &&
        report.supported && report.version == realvr_aspect::supported_file_version &&
        report.headset.id && report.headset.recommended[0].valid() &&
        report.headset.recommended[1].valid() && compare(report).has_value();
}

LogGeometry read_log_geometry(std::string_view text) noexcept {
    LogGeometry result;
    while (!text.empty()) {
        const auto end = text.find('\n');
        if (end == std::string_view::npos) break; // writer may be halfway through the last line
        const auto line = text.substr(0, end);
        text.remove_prefix(end + 1);
        constexpr std::string_view attach = "with initial size ";
        if (line.find("Calling AttachD3D ") != std::string_view::npos ||
            line.find("Calling AttachVk ") != std::string_view::npos) {
            const auto pos = line.find(attach);
            if (pos == std::string_view::npos) continue;
            const auto from = line.data() + pos + attach.size();
            const auto last = line.data() + line.size();
            Size size;
            const auto width = std::from_chars(from, last, size.width);
            if (width.ec == std::errc{} && width.ptr != last && *width.ptr == 'x' &&
                std::from_chars(width.ptr + 1, last, size.height).ec == std::errc{} && size.valid()) {
                result = {size, {}, {}};
            }
        } else if (line.find("Initializing R.E.A.L. VR") != std::string_view::npos) {
            result = {};
        } else {
            const auto reported = line.find("Reported ") != std::string_view::npos;
            const auto eye = line.find(reported ? "Reported left  eye FOV:" : "Using left  eye FOV:") !=
                std::string_view::npos ? 0 :
                line.find(reported ? "Reported right eye FOV:" : "Using right eye FOV:") != std::string_view::npos ? 1 : -1;
            if (eye < 0) continue;
            Bounds bounds;
            const auto read = [&line](std::string_view name, float& target) {
                const auto pos = line.find(name);
                return pos != std::string_view::npos &&
                    std::from_chars(line.data() + pos + name.size(), line.data() + line.size(), target).ec == std::errc{};
            };
            if (read("U = ", bounds.up) && read("D = ", bounds.down) &&
                read("L = ", bounds.left) && read("R = ", bounds.right)) {
                bounds.left = -bounds.left;
                bounds.down = -bounds.down;
                if (bounds.valid()) (reported ? result.reported_fov : result.fov)[eye] = bounds;
            }
        }
    }
    return result;
}

namespace {
constexpr auto section = L"observations-v1";
std::filesystem::path report_path() { return autonomous::common_folder() / L"lr-resolution.ini"; }

Report read(const std::filesystem::path& path, const realvr_aspect::Title& title) {
    wchar_t text[2048]{};
    if (!GetPrivateProfileStringW(section, title.executable, L"", text, ARRAYSIZE(text), path.c_str())) return {};
    std::wistringstream in(text);
    in.imbue(std::locale::classic());
    Report report;
    unsigned setup{};
    in >> report.launch >> report.version >> report.supported >> setup >> report.headset.id >> report.headset.ipd_mm;
    const auto size = [&in](Size& value) { in >> value.width >> value.height; };
    const auto fov = [&in](Bounds& value) { in >> value.left >> value.right >> value.down >> value.up; };
    size(report.source);
    size(report.applied_size);
    for (unsigned i = 0; i < 2; ++i) {
        size(report.headset.recommended[i]);
        size(report.submitted[i]);
        fov(report.headset.fov[i]);
        fov(report.submitted_fov[i]);
        fov(report.luke_fov[i]);
    }
    if (!in || setup > unsigned(Setup::failed)) return {};
    report.setup = static_cast<Setup>(setup);
    return report;
}
}

Report load(const realvr_aspect::Title& title) noexcept {
    try { return read(report_path(), title); } catch (...) { return {}; }
}

Headset latest_headset() noexcept {
    try {
        const auto path = report_path();
        Report latest;
        for (const auto& title : realvr_aspect::titles) {
            auto report = read(path, title);
            if (report.launch > latest.launch &&
                report.headset.recommended[0].valid() && report.headset.recommended[1].valid()) latest = report;
        }
        return latest.headset;
    } catch (...) { return {}; }
}

bool save(const realvr_aspect::Title& title, const Report& report) noexcept {
    try {
        // Luke can replace its OpenXR session during a resize. Serialize the
        // launch check and write between the old and new session observers.
        static std::mutex writes;
        std::scoped_lock lock(writes);
        const auto path = report_path();
        if (read(path, title).launch > report.launch) return true;
        std::filesystem::create_directories(path.parent_path());
        std::wostringstream out;
        out.imbue(std::locale::classic());
        out << std::setprecision(9) << report.launch << ' ' << report.version << ' ' << report.supported << ' ' <<
            unsigned(report.setup) << ' ' << report.headset.id << ' ' << report.headset.ipd_mm;
        const auto size = [&out](Size value) { out << ' ' << value.width << ' ' << value.height; };
        const auto fov = [&out](Bounds value) {
            out << ' ' << value.left << ' ' << value.right << ' ' << value.down << ' ' << value.up;
        };
        size(report.source);
        size(report.applied_size);
        for (unsigned i = 0; i < 2; ++i) {
            size(report.headset.recommended[i]);
            size(report.submitted[i]);
            fov(report.headset.fov[i]);
            fov(report.submitted_fov[i]);
            fov(report.luke_fov[i]);
        }
        return WritePrivateProfileStringW(section, title.executable, out.str().c_str(), path.c_str()) != FALSE;
    } catch (...) { return false; }
}

} // namespace xrfg::realvr_resolution
