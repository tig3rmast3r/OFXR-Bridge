#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace xrfg::foveated {

// UI/INI preset indices for the center (fovea) DLSS SR pass.
// Maps cleanly to NVSDK_NGX_DLSS_Hint_Render_Preset values.
enum class CenterPreset : int {
    game_default = 0,
    preset_e = 1,
    preset_f = 2,
    preset_j = 3,
    preset_k = 4,
    preset_l = 5,
    preset_m = 6,
};

// UI/INI preset indices for the periphery pass (0 = Off / Bilinear, no periphery DLSS).
enum class PeripheryPreset : int {
    off_bilinear = 0,
    game_default = 1,
    preset_e = 2,
    preset_f = 3,
    preset_j = 4,
    preset_k = 5,
    preset_l = 6,
    preset_m = 7,
};

inline constexpr int kCenterPresetCount = 7;
inline constexpr int kPeripheryPresetCount = 8;

// Convert CenterPreset index to NVSDK_NGX_DLSS_Hint_Render_Preset integer value.
[[nodiscard]] constexpr std::uint32_t center_preset_to_ngx(int preset) noexcept {
    switch (preset) {
    case 1: return 5u;  // E (CNN)
    case 2: return 6u;  // F (CNN)
    case 3: return 10u; // J (Transformer)
    case 4: return 11u; // K (Transformer)
    case 5: return 12u; // L (Transformer Ultra Perf)
    case 6: return 13u; // M (Transformer Perf)
    default: return 0u; // Default (Game)
    }
}

// Convert PeripheryPreset index (1..7) to NVSDK_NGX_DLSS_Hint_Render_Preset integer value.
// Returns 0 for game_default or off_bilinear.
[[nodiscard]] constexpr std::uint32_t periphery_preset_to_ngx(int preset) noexcept {
    if (preset <= 1) return 0u;
    return center_preset_to_ngx(preset - 1);
}

[[nodiscard]] constexpr const char* center_preset_short_name(int preset) noexcept {
    switch (preset) {
    case 1: return "E";
    case 2: return "F";
    case 3: return "J";
    case 4: return "K";
    case 5: return "L";
    case 6: return "M";
    default: return "Game";
    }
}

[[nodiscard]] constexpr const char* periphery_preset_short_name(int preset) noexcept {
    if (preset <= 0) return "Bilinear";
    return center_preset_short_name(preset - 1);
}

// Allowed periphery resolution scale percentages.
[[nodiscard]] constexpr int sanitize_periphery_scale(int scale) noexcept {
    if (scale <= 58) return 50;
    if (scale <= 71) return 67;
    if (scale <= 87) return 75;
    return 100;
}

struct EyeOpticalCenter {
    float u{0.5f};
    float v{0.5f};
    bool valid{};
};

// Compute normalized D3D texture coordinates (u in [0,1] left->right, v in [0,1] top->bottom)
// of the optical center (gaze straight ahead, ray = (0, 0, -1)) from OpenXR asymmetric FOV angles.
[[nodiscard]] inline EyeOpticalCenter optical_center_from_fov(
    float angle_left, float angle_right, float angle_up, float angle_down) noexcept {
    EyeOpticalCenter out{};
    if (!std::isfinite(angle_left) || !std::isfinite(angle_right) ||
        !std::isfinite(angle_up) || !std::isfinite(angle_down)) {
        return out;
    }
    if (!(angle_right > angle_left) || !(angle_up > angle_down)) {
        return out;
    }
    constexpr float kMaxAngle = 1.55f; // < pi/2
    if (std::abs(angle_left) >= kMaxAngle || std::abs(angle_right) >= kMaxAngle ||
        std::abs(angle_up) >= kMaxAngle || std::abs(angle_down) >= kMaxAngle) {
        return out;
    }
    const float tan_l = std::tan(angle_left);
    const float tan_r = std::tan(angle_right);
    const float tan_u = std::tan(angle_up);
    const float tan_d = std::tan(angle_down);
    const float denom_x = tan_r - tan_l;
    const float denom_y = tan_u - tan_d;
    if (!(denom_x > 1e-4f) || !(denom_y > 1e-4f)) return out;
    const float u = -tan_l / denom_x;
    const float v = tan_u / denom_y;
    if (!std::isfinite(u) || !std::isfinite(v)) return out;
    out.u = std::clamp(u, 0.15f, 0.85f);
    out.v = std::clamp(v, 0.15f, 0.85f);
    out.valid = true;
    return out;
}

// Compute the exact DLSS-buffer optical center (straight-ahead ray tan=0) from
// a row-vector perspective projection matrix (m[0]=focal_x, m[5]=focal_y,
// m[8]=center_x, m[9]=center_y, m[3]/m[7]=perspective, m[11]=forward_w).
// Symmetric Luke Ross cameras have m[8]=0, m[9]=0 -> exact (0.5, 0.5).
[[nodiscard]] inline EyeOpticalCenter optical_center_from_projection(
    const std::array<float, 16>& proj) noexcept {
    EyeOpticalCenter out{};
    for (float v : proj) {
        if (!std::isfinite(v)) return out;
    }
    const double forward_w = proj[11];
    if (forward_w == 0.0) return out;
    const double forward_z = std::copysign(1.0, forward_w);
    const double denom = forward_w * forward_z;
    if (denom == 0.0) return out;
    const double ndc_x = (static_cast<double>(proj[8]) * forward_z) / denom;
    const double ndc_y = (static_cast<double>(proj[9]) * forward_z) / denom;
    const double u = (ndc_x + 1.0) * 0.5;
    const double v = (1.0 - ndc_y) * 0.5;
    if (!std::isfinite(u) || !std::isfinite(v)) return out;
    if (u < 0.15 || u > 0.85 || v < 0.15 || v > 0.85) return out;
    out.u = static_cast<float>(u);
    out.v = static_cast<float>(v);
    out.valid = true;
    return out;
}

struct BoxParams {
    float center_width{0.45f};     // visible center box width fraction [0.20, 0.90]
    float center_height{0.45f};    // visible center box height fraction [0.20, 0.90]
    float offset_x{0.0f};          // horizontal offset [-0.25, 0.25], mirrored for right eye
    float offset_y{0.0f};          // vertical offset [-0.25, 0.25] (+ shifts down in UV)
    float transition{0.10f};       // feather band fraction of half-box [0.02, 0.25]
    float history_guard{0.06f};    // extra evaluated margin per side [0.0, 0.15]
    int periphery_scale{50};       // 50, 67, 75, or 100
    bool use_optical_center{true};
};

struct EyeFoveatedLayout {
    // Eye sub-region inside the game's render and output textures (handles single-eye & SBS).
    std::uint32_t eye_render_x{}, eye_render_y{}, eye_render_w{}, eye_render_h{};
    std::uint32_t eye_output_x{}, eye_output_y{}, eye_output_w{}, eye_output_h{};

    // Center crop in render space (absolute coordinates in game's render texture).
    std::uint32_t center_render_x{}, center_render_y{}, center_render_w{}, center_render_h{};
    // Center DLSS private output dimensions (matching game's upscale ratio).
    std::uint32_t center_out_w{}, center_out_h{};

    // Exact normalized UV bounds of the evaluated center crop within this eye [0, 1].
    // Used by the composite shader for sub-pixel exact alignment regardless of upscale ratio.
    float eval_u0{}, eval_v0{}, eval_u1{}, eval_v1{};

    // Visible display box in normalized eye UV space [0, 1] (inside eval bounds).
    float disp_u0{}, disp_v0{}, disp_u1{}, disp_v1{};
    // Feather transition width in normalized eye UV space.
    float feather_u{}, feather_v{};

    // Periphery DLSS dimensions (for this eye).
    std::uint32_t periph_render_w{}, periph_render_h{};
    std::uint32_t periph_out_w{}, periph_out_h{};

    // Scale factors for periphery motion vectors & jitter when periphery_scale < 100.
    float periph_mv_scale_x{1.0f};
    float periph_mv_scale_y{1.0f};

    bool valid{};
};

[[nodiscard]] inline std::uint32_t align_even_clamped(
    std::uint32_t value, std::uint32_t min_val, std::uint32_t max_val) noexcept {
    if (max_val < min_val) return max_val;
    std::uint32_t v = std::clamp(value, min_val, max_val);
    v &= ~1u;
    if (v < min_val) v = std::min(max_val, (min_val + 1u) & ~1u);
    return std::max(2u, v);
}

// Compute the foveated layout for one eye inside a game's DLSS render/output rectangle.
// eye_index: 0 = left (or mono), 1 = right.
// eye_count: 1 = single-eye evaluation, 2 = side-by-side double-wide evaluation.
[[nodiscard]] inline EyeFoveatedLayout compute_eye_layout(
    std::uint32_t full_render_x, std::uint32_t full_render_y,
    std::uint32_t full_render_w, std::uint32_t full_render_h,
    std::uint32_t full_output_x, std::uint32_t full_output_y,
    std::uint32_t full_output_w, std::uint32_t full_output_h,
    int eye_index, int eye_count,
    EyeOpticalCenter optical,
    const BoxParams& params) noexcept {
    EyeFoveatedLayout out{};
    if (full_render_w < 128u || full_render_h < 128u ||
        full_output_w < 128u || full_output_h < 128u) {
        return out;
    }
    const bool sbs = eye_count == 2;
    const std::uint32_t eye_rw = sbs ? (full_render_w / 2u) : full_render_w;
    const std::uint32_t eye_ow = sbs ? (full_output_w / 2u) : full_output_w;
    if (eye_rw < 128u || eye_ow < 128u) return out;

    out.eye_render_x = full_render_x + (sbs && eye_index == 1 ? eye_rw : 0u);
    out.eye_render_y = full_render_y;
    out.eye_render_w = eye_rw;
    out.eye_render_h = full_render_h;

    out.eye_output_x = full_output_x + (sbs && eye_index == 1 ? eye_ow : 0u);
    out.eye_output_y = full_output_y;
    out.eye_output_w = eye_ow;
    out.eye_output_h = full_output_h;

    const float base_u = (params.use_optical_center && optical.valid) ? optical.u : 0.5f;
    const float base_v = (params.use_optical_center && optical.valid) ? optical.v : 0.5f;

    const float box_w = std::clamp(params.center_width, 0.20f, 0.90f);
    const float box_h = std::clamp(params.center_height, 0.20f, 0.90f);
    const float off_x = std::clamp(params.offset_x, -0.25f, 0.25f) * (eye_index == 1 ? -1.0f : 1.0f);
    const float off_y = std::clamp(params.offset_y, -0.25f, 0.25f);
    const float guard = std::clamp(params.history_guard, 0.0f, 0.15f);
    const float trans = std::clamp(params.transition, 0.02f, 0.25f);

    const float cu = std::clamp(base_u + off_x, box_w * 0.5f, 1.0f - box_w * 0.5f);
    const float cv = std::clamp(base_v + off_y, box_h * 0.5f, 1.0f - box_h * 0.5f);

    // Evaluated region includes the history guard margin on each side.
    const float eval_w_frac = std::min(1.0f, box_w + 2.0f * guard);
    const float eval_h_frac = std::min(1.0f, box_h + 2.0f * guard);

    // Quantize crop width/height to even render texels (>= 64).
    const std::uint32_t min_crop = 64u;
    const std::uint32_t crop_rw = align_even_clamped(
        static_cast<std::uint32_t>(std::lround(eval_w_frac * static_cast<float>(eye_rw))),
        min_crop, eye_rw);
    const std::uint32_t crop_rh = align_even_clamped(
        static_cast<std::uint32_t>(std::lround(eval_h_frac * static_cast<float>(full_render_h))),
        min_crop, full_render_h);

    // Place crop origin in render space (relative to this eye, even-aligned, clamped).
    const int ideal_rx = static_cast<int>(std::lround(cu * static_cast<float>(eye_rw))) -
                         static_cast<int>(crop_rw / 2u);
    const int ideal_ry = static_cast<int>(std::lround(cv * static_cast<float>(full_render_h))) -
                         static_cast<int>(crop_rh / 2u);
    const int max_rx = static_cast<int>(eye_rw - crop_rw);
    const int max_ry = static_cast<int>(full_render_h - crop_rh);
    const std::uint32_t rel_rx = static_cast<std::uint32_t>(std::clamp(ideal_rx, 0, max_rx)) & ~1u;
    const std::uint32_t rel_ry = static_cast<std::uint32_t>(std::clamp(ideal_ry, 0, max_ry)) & ~1u;

    out.center_render_x = out.eye_render_x + rel_rx;
    out.center_render_y = out.eye_render_y + rel_ry;
    out.center_render_w = crop_rw;
    out.center_render_h = crop_rh;

    // Exact UV span of the packed render crop within the eye.
    out.eval_u0 = static_cast<float>(rel_rx) / static_cast<float>(eye_rw);
    out.eval_v0 = static_cast<float>(rel_ry) / static_cast<float>(full_render_h);
    out.eval_u1 = static_cast<float>(rel_rx + crop_rw) / static_cast<float>(eye_rw);
    out.eval_v1 = static_cast<float>(rel_ry + crop_rh) / static_cast<float>(full_render_h);

    // Output resolution of the center DLSS feature preserves the game's upscale ratio.
    const double scale_x = static_cast<double>(eye_ow) / static_cast<double>(eye_rw);
    const double scale_y = static_cast<double>(full_output_h) / static_cast<double>(full_render_h);
    out.center_out_w = align_even_clamped(
        static_cast<std::uint32_t>(std::llround(static_cast<double>(crop_rw) * scale_x)),
        min_crop, eye_ow);
    out.center_out_h = align_even_clamped(
        static_cast<std::uint32_t>(std::llround(static_cast<double>(crop_rh) * scale_y)),
        min_crop, full_output_h);

    // Displayed box is clamped strictly inside the evaluated crop bounds (keeping a small inset if guard > 0).
    const float disp_half_w = std::min(box_w * 0.5f, (out.eval_u1 - out.eval_u0) * 0.5f);
    const float disp_half_h = std::min(box_h * 0.5f, (out.eval_v1 - out.eval_v0) * 0.5f);
    const float eval_cu = 0.5f * (out.eval_u0 + out.eval_u1);
    const float eval_cv = 0.5f * (out.eval_v0 + out.eval_v1);
    out.disp_u0 = std::max(out.eval_u0, eval_cu - disp_half_w);
    out.disp_u1 = std::min(out.eval_u1, eval_cu + disp_half_w);
    out.disp_v0 = std::max(out.eval_v0, eval_cv - disp_half_h);
    out.disp_v1 = std::min(out.eval_v1, eval_cv + disp_half_h);

    // Feather width is a fraction of the visible box size, clamped to half the visible box.
    out.feather_u = std::clamp(trans * (out.disp_u1 - out.disp_u0), 0.002f, 0.45f * (out.disp_u1 - out.disp_u0));
    out.feather_v = std::clamp(trans * (out.disp_v1 - out.disp_v0), 0.002f, 0.45f * (out.disp_v1 - out.disp_v0));

    // Periphery dimensions.
    const int pscale = sanitize_periphery_scale(params.periphery_scale);
    if (pscale >= 100) {
        out.periph_render_w = eye_rw;
        out.periph_render_h = full_render_h;
        out.periph_out_w = eye_ow;
        out.periph_out_h = full_output_h;
        out.periph_mv_scale_x = 1.0f;
        out.periph_mv_scale_y = 1.0f;
    } else {
        const double factor = static_cast<double>(pscale) / 100.0;
        out.periph_render_w = align_even_clamped(
            static_cast<std::uint32_t>(std::llround(static_cast<double>(eye_rw) * factor)),
            min_crop, eye_rw);
        out.periph_render_h = align_even_clamped(
            static_cast<std::uint32_t>(std::llround(static_cast<double>(full_render_h) * factor)),
            min_crop, full_render_h);
        out.periph_out_w = align_even_clamped(
            static_cast<std::uint32_t>(std::llround(static_cast<double>(eye_ow) * factor)),
            min_crop, eye_ow);
        out.periph_out_h = align_even_clamped(
            static_cast<std::uint32_t>(std::llround(static_cast<double>(full_output_h) * factor)),
            min_crop, full_output_h);
        out.periph_mv_scale_x = static_cast<float>(out.periph_render_w) / static_cast<float>(eye_rw);
        out.periph_mv_scale_y = static_cast<float>(out.periph_render_h) / static_cast<float>(full_render_h);
    }

    out.valid = true;
    return out;
}

// Relative DLSS compute weight for workload estimation (Transformer = 1.0, CNN = 0.45, Bilinear = 0).
[[nodiscard]] constexpr float dlss_preset_compute_weight(int center_preset_index) noexcept {
    switch (center_preset_index) {
    case 1: // E (CNN)
    case 2: // F (CNN)
        return 0.45f;
    default: // Game / J / K / L / M (Transformer class)
        return 1.0f;
    }
}

// Instant theoretical DLSS pass workload reduction percentage (positive = faster, negative = slower).
[[nodiscard]] inline float estimate_dlss_workload_reduction_pct(
    float center_width, float center_height, float history_guard,
    int center_preset, int periphery_preset, int periphery_scale) noexcept {
    const float cw = std::clamp(center_width, 0.20f, 0.90f);
    const float ch = std::clamp(center_height, 0.20f, 0.90f);
    const float guard = std::clamp(history_guard, 0.0f, 0.15f);
    const float ew = std::min(1.0f, cw + 2.0f * guard);
    const float eh = std::min(1.0f, ch + 2.0f * guard);
    const float center_cost = (ew * eh) * dlss_preset_compute_weight(center_preset);
    float periph_cost = 0.0f;
    if (periphery_preset > 0) {
        const float ps = static_cast<float>(sanitize_periphery_scale(periphery_scale)) / 100.0f;
        periph_cost = (ps * ps) * dlss_preset_compute_weight(periphery_preset - 1);
    }
    constexpr float kPackCompositeOverhead = 0.04f;
    const float total_cost = center_cost + periph_cost + kPackCompositeOverhead;
    return std::clamp((1.0f - total_cost) * 100.0f, -60.0f, 95.0f);
}

// Compute a quantile (e.g. 0.25 = P25 lower quartile) over up to 64 timing samples.
// Lower-quartile filtering rejects one-sided async-queue GPU preemption spikes while
// remaining stable against rare low anomalies.
[[nodiscard]] inline float percentile_value(
    const float* samples, std::size_t count, float fraction) noexcept {
    if (!samples || count == 0u) return 0.0f;
    float sorted[64]{};
    const std::size_t n = std::min<std::size_t>(count, 64u);
    for (std::size_t i = 0; i < n; ++i) sorted[i] = samples[i];
    std::sort(sorted, sorted + n);
    const float pos = std::clamp(fraction, 0.0f, 1.0f) * static_cast<float>(n - 1u);
    const std::size_t lo = static_cast<std::size_t>(pos);
    const std::size_t hi = std::min(n - 1u, lo + 1u);
    const float t = pos - static_cast<float>(lo);
    return sorted[lo] * (1.0f - t) + sorted[hi] * t;
}

// Trimmed mean (dropping 10% from each tail when n >= 8) for DLSS evaluation intervals.
// Preserves exact average across bimodal stereo pairs ([4ms, 18ms, 4ms, 18ms] -> 11ms)
// while rejecting occasional loading/menu hitches.
[[nodiscard]] inline float trimmed_mean_interval(
    const float* samples, std::size_t count) noexcept {
    if (!samples || count == 0u) return 0.0f;
    float sorted[64]{};
    const std::size_t n = std::min<std::size_t>(count, 64u);
    for (std::size_t i = 0; i < n; ++i) sorted[i] = samples[i];
    std::sort(sorted, sorted + n);
    const std::size_t trim = (n >= 8u) ? std::max<std::size_t>(1u, n / 10u) : 0u;
    double sum = 0.0;
    std::size_t kept = 0u;
    for (std::size_t i = trim; i + trim < n; ++i) {
        sum += static_cast<double>(sorted[i]);
        ++kept;
    }
    return kept ? static_cast<float>(sum / static_cast<double>(kept)) : 0.0f;
}

struct FoveatedGainSummary {
    bool gpu_measured{};        // true when real D3D12 GPU baseline + foveated timings exist
    float dlss_baseline_ms{};   // per-pass original full-eye DLSS GPU ms
    float dlss_foveated_ms{};   // per-pass foveated (pack + center + periph + composite) GPU ms
    float dlss_reduction_pct{}; // measured DLSS speedup % (or workload estimate when !gpu_measured)
    float saved_ms_per_frame{}; // estimated ms saved per rendered game frame
    bool fps_gain_valid{};      // true when saved_ms and real DLSS/game interval are valid
    float est_fps_gain_pct{};   // estimated % FPS gain = saved_per_pass / dlss_eval_interval_ms * 100
};

// Compute live measured (or estimated) DLSS & FPS gain.
// Primary denominator is dlss_eval_interval_ms (measured wall-clock interval between DLSS calls),
// which is exact across 1X, 2X, OSR, AER 4X, native stereo (2 calls/frame), and SBS (1 call/frame)
// because passes_per_frame cancels out automatically:
//   (saved_per_pass * passes) / (dlss_eval_interval_ms * passes) == saved_per_pass / dlss_eval_interval_ms.
// fallback_frame_ms (1000 / real_fps, NEVER cycle_length_ms) is only used before dlss_eval_interval_ms fills.
[[nodiscard]] inline FoveatedGainSummary compute_foveated_gain(
    bool gpu_timing_valid,
    float baseline_ms,
    float foveated_ms,
    std::uint32_t passes_per_frame,
    float dlss_eval_interval_ms,
    float fallback_frame_ms,
    float center_width, float center_height, float history_guard,
    int center_preset, int periphery_preset, int periphery_scale) noexcept {
    FoveatedGainSummary out{};
    if (gpu_timing_valid && std::isfinite(baseline_ms) && std::isfinite(foveated_ms) &&
        baseline_ms > 0.05f && foveated_ms > 0.01f) {
        out.gpu_measured = true;
        out.dlss_baseline_ms = baseline_ms;
        out.dlss_foveated_ms = foveated_ms;
        const float saved_per_pass = baseline_ms - foveated_ms;
        out.dlss_reduction_pct = std::clamp(
            saved_per_pass / baseline_ms * 100.0f, -99.0f, 99.0f);
        const float passes = static_cast<float>(std::clamp(passes_per_frame, 1u, 2u));
        out.saved_ms_per_frame = saved_per_pass * passes;
        if (std::isfinite(dlss_eval_interval_ms) && dlss_eval_interval_ms > 0.5f && dlss_eval_interval_ms < 250.0f) {
            out.fps_gain_valid = true;
            out.est_fps_gain_pct = std::clamp(
                (saved_per_pass / dlss_eval_interval_ms) * 100.0f, -50.0f, 150.0f);
        } else if (std::isfinite(fallback_frame_ms) && fallback_frame_ms > 1.0f && fallback_frame_ms < 250.0f) {
            out.fps_gain_valid = true;
            out.est_fps_gain_pct = std::clamp(
                (out.saved_ms_per_frame / fallback_frame_ms) * 100.0f, -50.0f, 150.0f);
        }
    } else {
        out.dlss_reduction_pct = estimate_dlss_workload_reduction_pct(
            center_width, center_height, history_guard,
            center_preset, periphery_preset, periphery_scale);
    }
    return out;
}

} // namespace xrfg::foveated
