#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "xrfg/uevr_afr_osr.hpp"

namespace xrfg {

// OSR for stock praydog/REFramework's "Use AFR" (Alternate Frame Rendering).
//
// Stock REFramework renders one eye per game frame into two separate OpenXR
// swapchains (left on even frames, right on odd frames) and calls xrEndFrame
// once per pair of game frames. Under REFramework's default Very Late
// synchronisation mode, Eye 0 is released while no OpenXR frame is in progress
// (xrWaitFrame/xrBeginFrame/xrEndFrame all happen after Eye 1); under Early or
// Late synchronisation, xrWaitFrame/xrBeginFrame precede Eye 0.
//
// OFXR splits each pair on the eye swapchain releases:
//   1. On Eye 0 release: reconstruct Eye 1 from Eye 0 (and relocate Eye 0 to
//      the display slot pose), then insert an OpenXR frame (Wait+Begin+End in
//      Very Late, or End+Wait+Begin in Early/Late).
//   2. On Eye 1 release: reconstruct Eye 0 from Eye 1 (and relocate Eye 1 to
//      the display slot pose), then rewrite the poses (and displayTime when
//      needed) on REFramework's own xrEndFrame.
//
// RE Engine coordinates are in metres (units_per_metre = 1.0F) with reversed-Z
// depth (default near = 0.1 m, far = 3000.0 m).

constexpr float kReFrameworkDefaultNearMetres = 0.1F;
constexpr float kReFrameworkDefaultFarMetres = 3000.0F;
constexpr float kReFrameworkUnitsPerMetre = 1.0F;

struct ReFrameworkConfig {
    bool valid{};
    bool has_use_afr{};
    bool use_afr{};
    bool has_pd_rendering_technique{};
    int pd_rendering_technique{-1};
    bool has_async_rendering{};
    bool async_rendering{};
    float world_scale{1.0F};
};

inline std::string_view reframework_trim(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n'))
        s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n'))
        s.remove_suffix(1);
    return s;
}

inline bool reframework_parse_bool(std::string_view value, bool& out) noexcept {
    value = reframework_trim(value);
    if (value == "true" || value == "TRUE" || value == "True" || value == "1") {
        out = true;
        return true;
    }
    if (value == "false" || value == "FALSE" || value == "False" || value == "0") {
        out = false;
        return true;
    }
    return false;
}

// Parses stock REFramework's re2_fw_config.txt (flat key=value lines).
inline ReFrameworkConfig parse_reframework_config(std::string_view text) noexcept {
    ReFrameworkConfig cfg{};
    if (!text.empty()) cfg.valid = true;
    // Strip UTF-8 BOM if present.
    if (text.size() >= 3 &&
        static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF) {
        text.remove_prefix(3);
    }
    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t end = text.find('\n', pos);
        if (end == std::string_view::npos) end = text.size();
        std::string_view line = reframework_trim(text.substr(pos, end - pos));
        pos = end < text.size() ? end + 1 : text.size();
        if (line.empty() || line.front() == '#' || line.front() == ';') continue;
        const std::size_t eq = line.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string_view key = reframework_trim(line.substr(0, eq));
        const std::string_view val = reframework_trim(line.substr(eq + 1));
        if (key == "VR_AlternateFrameRendering") {
            bool b = false;
            if (reframework_parse_bool(val, b)) {
                cfg.has_use_afr = true;
                cfg.use_afr = b;
            }
        } else if (key == "VR_RenderingTechnique_V2") {
            if (!val.empty()) {
                int parsed = 0;
                bool any = false;
                bool neg = false;
                std::size_t i = 0;
                if (val[0] == '-') { neg = true; i = 1; }
                for (; i < val.size() && val[i] >= '0' && val[i] <= '9'; ++i) {
                    parsed = parsed * 10 + (val[i] - '0');
                    any = true;
                }
                if (any && i == val.size()) {
                    cfg.has_pd_rendering_technique = true;
                    cfg.pd_rendering_technique = neg ? -parsed : parsed;
                }
            }
        } else if (key == "VR_AsyncRendering_V3") {
            bool b = false;
            if (reframework_parse_bool(val, b)) {
                cfg.has_async_rendering = true;
                cfg.async_rendering = b;
            }
        } else if (key == "VR_WorldScale") {
            if (!val.empty() && val.size() < 32) {
                char buf[32]{};
                for (std::size_t i = 0; i < val.size(); ++i) buf[i] = val[i];
                const float parsed = static_cast<float>(std::strtod(buf, nullptr));
                if (std::isfinite(parsed) && parsed > 0.05F && parsed < 20.0F) cfg.world_scale = parsed;
            }
        }
    }
    return cfg;
}

// Off-reason bitmask for stock REFramework AFR OSR (0 = active):
//   1: session/control does not want Full OSR (binding, Luke, AFW mode, OSR setting, AER FG)
//   2: re2_fw_config.txt missing or unreadable
//   4: VR_AlternateFrameRendering is not enabled (Sequential / 2-frame mode)
//   8: PureDark AFW fork detected (PDAFWPlugin.dll loaded, or VR_RenderingTechnique_V2 without Use AFR)
//  16: no valid two-eye OpenXR projection layout
inline std::uint32_t reframework_afr_off_reasons(
    bool session_wanted,
    const ReFrameworkConfig& cfg,
    bool puredark_afw_loaded,
    bool layout_valid) noexcept {
    const bool pd_only_config = cfg.has_pd_rendering_technique && !cfg.has_use_afr;
    const bool pd_blocked = puredark_afw_loaded || pd_only_config;
    const bool afr_enabled = cfg.valid && cfg.has_use_afr && cfg.use_afr;
    return (session_wanted ? 0u : 1u) |
           (cfg.valid ? 0u : 2u) |
           (afr_enabled ? 0u : 4u) |
           (pd_blocked ? 8u : 0u) |
           (layout_valid ? 0u : 16u);
}

// True when stock REFramework's Use AFR pair should be split on Eye 0 release
// for AER Frame Gen (without running OSR), feeding OFXR true alternating
// single-eye submissions (delivery=1) instead of paired staggered frames.
inline bool reframework_aer_split_eligible(
    bool aer_mode_wanted,
    const ReFrameworkConfig& cfg,
    bool puredark_afw_loaded,
    bool layout_valid) noexcept {
    return reframework_afr_off_reasons(aer_mode_wanted, cfg, puredark_afw_loaded, layout_valid) == 0u;
}

// Reversed-Z projection for UE/OSR view axes (+x right, +y up, +z forward),
// row vectors (v' = v * M). Uses finite reversed-Z when far_plane > near_plane
// (RE Engine default: near = 0.1 m, far = 3000.0 m) and infinite reversed-Z
// when far_plane <= 0 or far_plane <= near_plane.
inline UevrMatrix reframework_projection_tangents(
    float l, float r, float u, float d, float near_plane, float far_plane = 0.0F) noexcept {
    UevrMatrix m{};
    m[0] = 2.0F / (r - l);
    m[8] = -(r + l) / (r - l);
    m[5] = 2.0F / (u - d);
    m[9] = -(u + d) / (u - d);
    m[11] = 1.0F;
    if (std::isfinite(far_plane) && far_plane > near_plane) {
        const float span = far_plane - near_plane;
        m[10] = -near_plane / span;
        m[14] = (near_plane * far_plane) / span;
    } else {
        m[10] = 0.0F;
        m[14] = near_plane;
    }
    return m;
}

// Builds a row-vector view-to-world matrix (+x right, +y up, +z forward) from a
// world-space orthonormal camera basis (e.g. Streamline constants) relative to
// a floating origin. Returns nullopt if the basis is non-finite or degenerate.
inline std::optional<UevrMatrix> reframework_view_to_world_from_basis(
    const std::array<float, 3>& right,
    const std::array<float, 3>& up,
    const std::array<float, 3>& forward,
    const std::array<float, 3>& position,
    const std::array<double, 3>& origin) noexcept {
    const auto finite3 = [](const std::array<float, 3>& v) {
        return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]);
    };
    const auto dot3 = [](const std::array<float, 3>& a, const std::array<float, 3>& b) {
        return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
    };
    if (!finite3(right) || !finite3(up) || !finite3(forward) || !finite3(position)) return {};
    if (std::abs(dot3(right, right) - 1.0F) > 0.05F ||
        std::abs(dot3(up, up) - 1.0F) > 0.05F ||
        std::abs(dot3(forward, forward) - 1.0F) > 0.05F ||
        std::abs(dot3(right, up)) > 0.05F ||
        std::abs(dot3(up, forward)) > 0.05F ||
        std::abs(dot3(forward, right)) > 0.05F) {
        return {};
    }
    UevrMatrix m{};
    for (int i = 0; i < 3; ++i) {
        m[0 + i] = right[i];
        m[4 + i] = up[i];
        m[8 + i] = forward[i];
        m[12 + i] = static_cast<float>(static_cast<double>(position[i]) - origin[i]);
    }
    m[15] = 1.0F;
    return m;
}

// Rejects inconsistent / alternating Streamline world cameras (e.g. 0.79 m /
// 1.13 m / 32 m jumps observed in RE9) so OSR never reprojects corrupt history.
constexpr float kReFrameworkMaxHistoryJumpMetres = 0.35F;
constexpr double kReFrameworkMaxHistoryTurnDegrees = 15.0;

inline bool reframework_world_camera_consistent(
    const UevrMatrix& expected_destination,
    const UevrMatrix& previous_peer,
    float units_per_metre,
    float* out_distance = nullptr,
    double* out_turn_degrees = nullptr) noexcept {
    const float dx = expected_destination[12] - previous_peer[12];
    const float dy = expected_destination[13] - previous_peer[13];
    const float dz = expected_destination[14] - previous_peer[14];
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    const double turn = uevr_turn_degrees(uevr_turn_between(expected_destination, previous_peer));
    if (out_distance) *out_distance = dist;
    if (out_turn_degrees) *out_turn_degrees = turn;
    if (!std::isfinite(dist) || !std::isfinite(turn)) return false;
    const float max_dist = kReFrameworkMaxHistoryJumpMetres * (units_per_metre > 0.0F ? units_per_metre : 1.0F);
    return dist <= max_dist && turn <= kReFrameworkMaxHistoryTurnDegrees;
}

// Estimates the display time of an upcoming Very Late inserted frame from the
// most recent xrWaitFrame prediction plus wall-clock nanoseconds elapsed since
// that wait returned.
inline std::int64_t reframework_estimate_very_late_display_time(
    std::int64_t last_wait_display_time,
    std::int64_t elapsed_ns,
    std::int64_t display_period_ns) noexcept {
    if (last_wait_display_time <= 0) return 0;
    const std::int64_t clamped_elapsed = std::clamp<std::int64_t>(elapsed_ns, 0, 250'000'000);
    std::int64_t estimated = last_wait_display_time + clamped_elapsed;
    if (display_period_ns > 0 && estimated < last_wait_display_time + display_period_ns) {
        estimated = last_wait_display_time + display_period_ns;
    }
    return estimated;
}

// Ensures OpenXR displayTime advances monotonically across inserted and native
// frames even when a virtual presenter returns a near-duplicate timestamp,
// while capping drift to at most one display period ahead of real time so fast
// virtual waits (e.g. VDXR) never ratchet xrLocateViews seconds into the future.
inline std::int64_t reframework_next_monotonic_display_time(
    std::int64_t candidate,
    std::int64_t previous_submitted,
    std::int64_t display_period_ns) noexcept {
    if (previous_submitted <= 0) return candidate;
    const std::int64_t step = display_period_ns > 0 ? display_period_ns : 1;
    const std::int64_t min_step = display_period_ns > 0 ? display_period_ns / 2 : 1;
    if (candidate < previous_submitted + min_step) {
        const std::int64_t bumped = previous_submitted + step;
        if (candidate > 0 && bumped > candidate + step) {
            return candidate + step;
        }
        return bumped;
    }
    return candidate;
}

enum class ReFrameworkInsertAction : std::uint8_t {
    none = 0,
    very_late_wait_begin_end = 1,
    active_frame_end_wait_begin = 2,
    capture_second_frame_pose = 3,
};

// Decides what frame-splitting action to take right after REFramework releases
// an eye swapchain image:
//  - First eye, no frame in progress (Very Late, default): run Wait -> Begin -> End.
//  - First eye, frame already begun (Early / Late): run End -> Wait -> Begin + rewrite next End.
//  - Second eye: stash relocated pose for REFramework's upcoming xrEndFrame.
inline ReFrameworkInsertAction reframework_decide_insert_action(
    bool reconstructed,
    bool first_eye,
    bool application_frame_in_progress) noexcept {
    if (!reconstructed) return ReFrameworkInsertAction::none;
    if (first_eye) {
        return application_frame_in_progress
            ? ReFrameworkInsertAction::active_frame_end_wait_begin
            : ReFrameworkInsertAction::very_late_wait_begin_end;
    }
    return ReFrameworkInsertAction::capture_second_frame_pose;
}

}  // namespace xrfg
