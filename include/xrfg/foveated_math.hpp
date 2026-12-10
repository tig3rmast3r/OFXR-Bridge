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

// Convert CenterPreset index to NVSDK_NGX_RayReconstruction_Hint_Render_Preset value.
// RR presets: 0=Default, 4=D (Transformer), 5=E (Latest Transformer), 6=F (Default RR2).
[[nodiscard]] constexpr std::uint32_t rr_center_preset_to_ngx(int preset) noexcept {
    switch (preset) {
    case 1: return 4u;  // E -> RR D (Transformer)
    case 2: return 6u;  // F -> RR F (RR2)
    case 3:             // J -> RR E (Latest Transformer)
    case 4:             // K -> RR E
    case 5:             // L -> RR E
    case 6: return 5u;  // M -> RR E
    default: return 0u; // Game default
    }
}

[[nodiscard]] constexpr std::uint32_t rr_periphery_preset_to_ngx(int preset) noexcept {
    if (preset <= 1) return 0u;
    return rr_center_preset_to_ngx(preset - 1);
}

// Adjust a 4x4 ViewToClip projection matrix (row-vector DX / col-major GL layout)
// for a normalized UV crop window [u0..u1] x [v0..v1] inside the full eye.
inline void crop_projection_matrix_for_subrect(
    const float in_m[16],
    float u0, float v0, float u1, float v1,
    float out_m[16]) noexcept {
    for (int i = 0; i < 16; ++i) out_m[i] = in_m[i];
    const float du = u1 - u0;
    const float dv = v1 - v0;
    if (!(du > 1e-4f) || !(dv > 1e-4f)) return;
    const float sx = 1.0f / du;
    const float sy = 1.0f / dv;
    const float tx = -(u0 + u1 - 1.0f) * sx;
    const float ty = -(1.0f - (v0 + v1)) * sy;
    // Column 0 (x_clip) and column 1 (y_clip) in row-vector / col-major storage:
    // x_clip' = sx * x_clip + tx * w_clip; y_clip' = sy * y_clip + ty * w_clip.
    for (int r = 0; r < 4; ++r) {
        const float w_term = in_m[r * 4 + 3];
        out_m[r * 4 + 0] = in_m[r * 4 + 0] * sx + w_term * tx;
        out_m[r * 4 + 1] = in_m[r * 4 + 1] * sy + w_term * ty;
    }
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

[[nodiscard]] constexpr bool center_preset_is_transformer(int preset) noexcept {
    // J (3), K (4), L (5), M (6) are NVIDIA Transformer DLSS presets.
    return preset >= 3 && preset <= 6;
}

// Quick center-box size presets (square proportions for one-click tuning).
// Tight (32%) is optimized for Dynamic eye tracking; Balanced (45%) and Wide (60%) suit Fixed mode.
inline constexpr int kBoxSizePresetCount = 3;

[[nodiscard]] constexpr float box_size_preset_fraction(int preset_index) noexcept {
    switch (preset_index) {
    case 0: return 0.32f; // Tight (Dynamic eye tracking)
    case 1: return 0.45f; // Balanced (default Fixed)
    case 2: return 0.60f; // Wide
    default: return 0.45f;
    }
}

// Returns 0 (Tight), 1 (Balanced), 2 (Wide), or -1 if custom width/height sliders are used.
[[nodiscard]] inline int match_box_size_preset(float width, float height) noexcept {
    for (int i = 0; i < kBoxSizePresetCount; ++i) {
        const float f = box_size_preset_fraction(i);
        if (std::fabs(width - f) <= 0.015f && std::fabs(height - f) <= 0.015f) {
            return i;
        }
    }
    return -1;
}

// Allowed periphery resolution scale percentages.
[[nodiscard]] constexpr int sanitize_periphery_scale(int scale) noexcept {
    if (scale <= 29) return 25;
    if (scale <= 41) return 33;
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

struct EyeFovAngles {
    float left{};
    float right{};
    float up{};
    float down{};
    bool valid{};
};

struct GazeRay {
    float x{};
    float y{};
    float z{-1.0f};
    bool valid{};
    bool tracked{};
};

struct EyeProjectionInfo {
    float optical_u{0.5f};
    float optical_v{0.5f};
    float focal_x{};
    float focal_y{};
    bool optical_valid{};
    bool focal_valid{};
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

// Rotate a 3D vector by the inverse (conjugate) of unit quaternion q = (qx, qy, qz, qw),
// transforming a VIEW-space ray into a canted eye's local view space.
[[nodiscard]] inline std::array<float, 3> rotate_vec_by_conj_quaternion(
    float vx, float vy, float vz,
    float qx, float qy, float qz, float qw) noexcept {
    const double n2 = double(qx) * qx + double(qy) * qy + double(qz) * qz + double(qw) * qw;
    if (!(n2 > 1e-6)) return {vx, vy, vz};
    const double inv_n = 1.0 / std::sqrt(n2);
    // Conjugate quaternion q* = (-x, -y, -z, w)
    const double x = -qx * inv_n, y = -qy * inv_n, z = -qz * inv_n, w = qw * inv_n;
    // v' = v + 2 * cross(q_xyz, cross(q_xyz, v) + w * v)
    const double tx = 2.0 * (y * vz - z * vy);
    const double ty = 2.0 * (z * vx - x * vz);
    const double tz = 2.0 * (x * vy - y * vx);
    return {
        static_cast<float>(vx + w * tx + (y * tz - z * ty)),
        static_cast<float>(vy + w * ty + (z * tx - x * tz)),
        static_cast<float>(vz + w * tz + (x * ty - y * tx))
    };
}

// Compute the straight-ahead (head-forward (0, 0, -1) in VIEW space) optical center
// in normalized D3D texture UV [0, 1]^2 for one eye, accounting for canted display
// orientation (eye_orient_xyzw = XrView::pose.orientation relative to VIEW space).
// On parallel HMDs (identity quaternion) this matches optical_center_from_fov; on
// canted HMDs (Pimax, Sboys3 driver with large rotation), rotating (0, 0, -1) by
// conjugate(eye_orient_xyzw) places both eyes' Fixed foveated boxes on the exact same
// straight-ahead world point so they fuse into one single rectangle.
[[nodiscard]] inline EyeOpticalCenter optical_center_from_fov_and_orientation(
    const EyeFovAngles& fov,
    const std::array<float, 4>& eye_orient_xyzw,
    bool has_eye_orient) noexcept {
    if (!fov.valid) return {};
    if (!has_eye_orient) {
        return optical_center_from_fov(fov.left, fov.right, fov.up, fov.down);
    }
    const auto local_ray = rotate_vec_by_conj_quaternion(
        0.0f, 0.0f, -1.0f,
        eye_orient_xyzw[0], eye_orient_xyzw[1], eye_orient_xyzw[2], eye_orient_xyzw[3]);
    if (!(local_ray[2] < -0.05f)) {
        return optical_center_from_fov(fov.left, fov.right, fov.up, fov.down);
    }
    const float tx = local_ray[0] / -local_ray[2];
    const float ty = local_ray[1] / -local_ray[2];
    const float tan_l = std::tan(fov.left);
    const float tan_r = std::tan(fov.right);
    const float tan_u = std::tan(fov.up);
    const float tan_d = std::tan(fov.down);
    const float denom_x = tan_r - tan_l;
    const float denom_y = tan_u - tan_d;
    if (!(denom_x > 1e-4f) || !(denom_y > 1e-4f)) return {};
    const float u = (tx - tan_l) / denom_x;
    const float v = (tan_u - ty) / denom_y;
    if (!std::isfinite(u) || !std::isfinite(v)) return {};
    EyeOpticalCenter out{};
    out.u = std::clamp(u, 0.05f, 0.95f);
    out.v = std::clamp(v, 0.05f, 0.95f);
    out.valid = true;
    return out;
}

// Normalized position of an OpenXR projection view's subImage.imageRect inside
// its eye swapchain texture [0, 1]^2. When an app/mod (e.g. UEVR) renders a
// symmetric oversized eye texture and submits a cropped subImage.imageRect
// corresponding to the asymmetric HMD XrFovf, FOV/gaze UVs in [0, 1]^2 live in
// imageRect space and must be mapped into full eye-buffer UV space via
//   u_buf = u0 + u_fov * (u1 - u0)
//   v_buf = v0 + v_fov * (v1 - v0)
// so both eyes fuse on the straight-ahead optical axis instead of double-shifting.
struct EyeSubImageRect {
    float u0{0.0f};
    float v0{0.0f};
    float u1{1.0f};
    float v1{1.0f};
    std::uint32_t eye_tex_w{0};
    std::uint32_t eye_tex_h{0};
    std::uint32_t rect_w{0};
    std::uint32_t rect_h{0};
    bool valid{false};

    [[nodiscard]] bool is_cropped() const noexcept {
        return valid &&
            (u1 - u0) > 0.1f && (v1 - v0) > 0.1f &&
            (u0 > 1e-3f || v0 > 1e-3f || u1 < 1.0f - 1e-3f || v1 < 1.0f - 1e-3f);
    }
};

[[nodiscard]] inline bool is_sbs_projection_subimages(
    bool same_swapchain_and_slice,
    std::uint32_t swapchain_w,
    std::int32_t rect0_x, std::int32_t rect0_w,
    std::int32_t rect1_x, std::int32_t rect1_w) noexcept {
    if (!same_swapchain_and_slice || swapchain_w < 128u || (swapchain_w % 2u) != 0u) {
        return false;
    }
    const std::int32_t half_w = static_cast<std::int32_t>(swapchain_w / 2u);
    const std::int32_t full_w = static_cast<std::int32_t>(swapchain_w);
    return rect0_w > 0 && rect1_w > 0 &&
        rect0_x >= 0 && (rect0_x + rect0_w) <= half_w &&
        rect1_x >= half_w && (rect1_x + rect1_w) <= full_w;
}

[[nodiscard]] inline EyeSubImageRect make_eye_sub_image_rect(
    std::int32_t rect_x, std::int32_t rect_y,
    std::int32_t rect_w, std::int32_t rect_h,
    std::uint32_t eye_tex_w, std::uint32_t eye_tex_h,
    std::uint32_t eye_origin_x = 0u, std::uint32_t eye_origin_y = 0u) noexcept {
    EyeSubImageRect out{};
    if (rect_w <= 0 || rect_h <= 0 || eye_tex_w < 64u || eye_tex_h < 64u) return out;
    const float rx0 = static_cast<float>(rect_x - static_cast<std::int32_t>(eye_origin_x));
    const float ry0 = static_cast<float>(rect_y - static_cast<std::int32_t>(eye_origin_y));
    const float u0 = rx0 / static_cast<float>(eye_tex_w);
    const float v0 = ry0 / static_cast<float>(eye_tex_h);
    const float u1 = (rx0 + static_cast<float>(rect_w)) / static_cast<float>(eye_tex_w);
    const float v1 = (ry0 + static_cast<float>(rect_h)) / static_cast<float>(eye_tex_h);
    if (!std::isfinite(u0) || !std::isfinite(v0) || !std::isfinite(u1) || !std::isfinite(v1)) return out;
    if (u0 < -0.01f || v0 < -0.01f || u1 > 1.01f || v1 > 1.01f) return out;
    out.u0 = std::clamp(u0, 0.0f, 1.0f);
    out.v0 = std::clamp(v0, 0.0f, 1.0f);
    out.u1 = std::clamp(u1, out.u0, 1.0f);
    out.v1 = std::clamp(v1, out.v0, 1.0f);
    if ((out.u1 - out.u0) < 0.20f || (out.v1 - out.v0) < 0.20f) return out;
    out.eye_tex_w = eye_tex_w;
    out.eye_tex_h = eye_tex_h;
    out.rect_w = static_cast<std::uint32_t>(rect_w);
    out.rect_h = static_cast<std::uint32_t>(rect_h);
    out.valid = true;
    return out;
}

// Returns true when an eye-sized DLSS output buffer (eye_buf_w x eye_buf_h)
// represents the full uncropped eye swapchain texture (requiring subImage crop
// remapping) rather than an already-cropped imageRect buffer.
[[nodiscard]] inline bool buffer_uses_sub_image_crop(
    std::uint32_t eye_buf_w, std::uint32_t eye_buf_h,
    const EyeSubImageRect& sub) noexcept {
    if (!sub.is_cropped()) return false;
    if (sub.eye_tex_w == 0u || sub.eye_tex_h == 0u || sub.rect_w == 0u || sub.rect_h == 0u) return true;
    const auto abs_diff = [](std::uint32_t a, std::uint32_t b) noexcept -> std::uint32_t {
        return a >= b ? (a - b) : (b - a);
    };
    const bool matches_rect = abs_diff(eye_buf_w, sub.rect_w) <= 16u && abs_diff(eye_buf_h, sub.rect_h) <= 16u;
    const bool matches_full = abs_diff(eye_buf_w, sub.eye_tex_w) <= 16u && abs_diff(eye_buf_h, sub.eye_tex_h) <= 16u;
    if (matches_rect && !matches_full) return false;
    return true;
}

[[nodiscard]] inline EyeOpticalCenter map_fov_uv_to_eye_buffer(
    const EyeOpticalCenter& fov_uv,
    const EyeSubImageRect& sub) noexcept {
    if (!fov_uv.valid || !sub.is_cropped()) return fov_uv;
    EyeOpticalCenter out{};
    out.u = std::clamp(sub.u0 + fov_uv.u * (sub.u1 - sub.u0), 0.05f, 0.95f);
    out.v = std::clamp(sub.v0 + fov_uv.v * (sub.v1 - sub.v0), 0.05f, 0.95f);
    out.valid = true;
    return out;
}

inline void map_fov_bounds_to_eye_buffer(
    float bounds[4],
    float feather_uv[2],
    const EyeSubImageRect& sub) noexcept {
    if (!sub.is_cropped()) return;
    const float su = sub.u1 - sub.u0;
    const float sv = sub.v1 - sub.v0;
    bounds[0] = std::clamp(sub.u0 + bounds[0] * su, 0.0f, 1.0f);
    bounds[1] = std::clamp(sub.v0 + bounds[1] * sv, 0.0f, 1.0f);
    bounds[2] = std::clamp(sub.u0 + bounds[2] * su, bounds[0], 1.0f);
    bounds[3] = std::clamp(sub.v0 + bounds[3] * sv, bounds[1], 1.0f);
    feather_uv[0] *= su;
    feather_uv[1] *= sv;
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

// Infer physical eye (0 = Left, 1 = Right, -1 = symmetric/ambiguous) directly from
// a per-evaluation ViewToClip projection matrix by comparing its horizontal optical
// center against the OpenXR per-eye FOV optical centers (or 0.5 asymmetry fallback).
// Gives exact per-frame eye identity even on shared single-handle stereo titles
// (e.g. REFramework / RE9 DLSS-RR alternating both eyes on one handle).
[[nodiscard]] inline int infer_eye_from_projection_matrix(
    const float view_to_clip[16],
    const EyeOpticalCenter& left_fov_optical,
    const EyeOpticalCenter& right_fov_optical) noexcept {
    if (!view_to_clip) return -1;
    std::array<float, 16> m{};
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(view_to_clip[i])) return -1;
        m[i] = view_to_clip[i];
    }
    // Extract optical u supporting both row-vector DX layout (ndc_x = m[8] / m[11])
    // and column-vector row-major layout (ndc_x = m[2] / m[14], e.g. RE Engine).
    EyeOpticalCenter proj_oc = optical_center_from_projection(m);
    const bool row_vec_has_shift = proj_oc.valid && std::fabs(proj_oc.u - 0.5f) > 0.005f;
    if (!row_vec_has_shift && std::fabs(m[14]) > 0.5f && std::fabs(m[2]) > 1e-4f) {
        const double ndc_x = static_cast<double>(m[2]) / static_cast<double>(m[14]);
        const double u = (ndc_x + 1.0) * 0.5;
        if (std::isfinite(u) && u >= 0.15 && u <= 0.85) {
            proj_oc.u = static_cast<float>(u);
            proj_oc.v = 0.5f;
            proj_oc.valid = true;
        }
    }
    if (!proj_oc.valid) return -1;
    if (left_fov_optical.valid && right_fov_optical.valid &&
        std::fabs(left_fov_optical.u - right_fov_optical.u) > 0.01f) {
        const float dl = std::fabs(proj_oc.u - left_fov_optical.u);
        const float dr = std::fabs(proj_oc.u - right_fov_optical.u);
        if (dl + 0.005f < dr) return 0;
        if (dr + 0.005f < dl) return 1;
        return -1;
    }
    if (proj_oc.u > 0.51f) return 0;
    if (proj_oc.u < 0.49f) return 1;
    return -1;
}

// Extract both the straight-ahead optical center and horizontal/vertical focal
// lengths (|m00 / m23|, |m11 / m23|) from a row-vector perspective projection matrix.
[[nodiscard]] inline EyeProjectionInfo projection_info_from_matrix(
    const std::array<float, 16>& proj) noexcept {
    EyeProjectionInfo out{};
    const EyeOpticalCenter center = optical_center_from_projection(proj);
    if (!center.valid) return out;
    out.optical_u = center.u;
    out.optical_v = center.v;
    out.optical_valid = true;
    const double fw = std::abs(static_cast<double>(proj[11]));
    if (fw > 1e-6) {
        const double fx = std::abs(static_cast<double>(proj[0])) / fw;
        const double fy = std::abs(static_cast<double>(proj[5])) / fw;
        if (std::isfinite(fx) && std::isfinite(fy) && fx > 0.1 && fx < 10.0 && fy > 0.1 && fy < 10.0) {
            out.focal_x = static_cast<float>(fx);
            out.focal_y = static_cast<float>(fy);
            out.focal_valid = true;
        }
    }
    return out;
}

// Rotate forward vector (0, 0, -1) by a unit orientation quaternion (qx, qy, qz, qw)
// to obtain the OpenXR VIEW-space gaze direction (+X right, +Y up, -Z forward).
[[nodiscard]] inline GazeRay gaze_direction_from_quaternion(
    float qx, float qy, float qz, float qw, bool tracked) noexcept {
    GazeRay out{};
    if (!std::isfinite(qx) || !std::isfinite(qy) || !std::isfinite(qz) || !std::isfinite(qw)) {
        return out;
    }
    const double n2 = double(qx) * qx + double(qy) * qy + double(qz) * qz + double(qw) * qw;
    if (!(n2 > 1e-6)) return out;
    const double inv_n = 1.0 / std::sqrt(n2);
    const double x = qx * inv_n, y = qy * inv_n, z = qz * inv_n, w = qw * inv_n;
    const double dx = -2.0 * (x * z + w * y);
    const double dy = -2.0 * (y * z - w * x);
    const double dz = 2.0 * (x * x + y * y) - 1.0;
    if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(dz) || dz >= -0.05) {
        return out;
    }
    out.x = static_cast<float>(dx);
    out.y = static_cast<float>(dy);
    out.z = static_cast<float>(dz);
    out.valid = true;
    out.tracked = tracked;
    return out;
}

// Project a VIEW-space gaze ray into normalized D3D texture UV [0, 1]^2 inside one eye's
// DLSS buffer. Handles all three VR projection topologies:
//   1. Exact DLSS projection matrix (Luke Ross + Streamline camera)
//   2. Luke Ross symmetric fallback (max(|tanL|, |tanR|) around (0.5, 0.5))
//   3. Native OpenXR / UEVR asymmetric XrFovf (with optional canted eye orientation)
[[nodiscard]] inline EyeOpticalCenter project_gaze_to_eye_uv(
    const GazeRay& gaze,
    const EyeFovAngles& xr_fov,
    const std::array<float, 4>& eye_orient_xyzw,
    bool has_eye_orient,
    bool luke_detected,
    const EyeProjectionInfo& dlss_proj) noexcept {
    EyeOpticalCenter out{};
    if (!gaze.valid || gaze.z >= -0.05f) return out;

    // 1. Exact game DLSS view_to_clip matrix (e.g. Cyberpunk 2077 / Luke Ross Streamline).
    if (dlss_proj.optical_valid && dlss_proj.focal_valid) {
        const float tx = gaze.x / -gaze.z;
        const float ty = gaze.y / -gaze.z;
        const float u = dlss_proj.optical_u + 0.5f * tx * dlss_proj.focal_x;
        const float v = dlss_proj.optical_v - 0.5f * ty * dlss_proj.focal_y;
        if (std::isfinite(u) && std::isfinite(v)) {
            out.u = std::clamp(u, 0.05f, 0.95f);
            out.v = std::clamp(v, 0.05f, 0.95f);
            out.valid = true;
            return out;
        }
    }

    // 2. Luke Ross symmetric pre-crop buffer fallback.
    if (luke_detected) {
        const float tx = gaze.x / -gaze.z;
        const float ty = gaze.y / -gaze.z;
        float half_tan_x = 1.0f;
        float half_tan_y = 1.0f;
        if (xr_fov.valid) {
            half_tan_x = std::max(0.25f, std::max(std::abs(std::tan(xr_fov.left)), std::abs(std::tan(xr_fov.right))));
            half_tan_y = std::max(0.25f, std::max(std::abs(std::tan(xr_fov.up)), std::abs(std::tan(xr_fov.down))));
        }
        const float u = 0.5f + tx / (2.0f * half_tan_x);
        const float v = 0.5f - ty / (2.0f * half_tan_y);
        if (std::isfinite(u) && std::isfinite(v)) {
            out.u = std::clamp(u, 0.05f, 0.95f);
            out.v = std::clamp(v, 0.05f, 0.95f);
            out.valid = true;
            return out;
        }
    }

    // 3. Native OpenXR / UEVR asymmetric XrFovf (accounting for canted displays if present).
    if (xr_fov.valid) {
        std::array<float, 3> local_ray{gaze.x, gaze.y, gaze.z};
        if (has_eye_orient) {
            local_ray = rotate_vec_by_conj_quaternion(
                gaze.x, gaze.y, gaze.z,
                eye_orient_xyzw[0], eye_orient_xyzw[1], eye_orient_xyzw[2], eye_orient_xyzw[3]);
        }
        if (local_ray[2] < -0.05f) {
            const float tx = local_ray[0] / -local_ray[2];
            const float ty = local_ray[1] / -local_ray[2];
            const float tan_l = std::tan(xr_fov.left);
            const float tan_r = std::tan(xr_fov.right);
            const float tan_u = std::tan(xr_fov.up);
            const float tan_d = std::tan(xr_fov.down);
            const float denom_x = tan_r - tan_l;
            const float denom_y = tan_u - tan_d;
            if (denom_x > 1e-4f && denom_y > 1e-4f) {
                const float u = (tx - tan_l) / denom_x;
                const float v = (tan_u - ty) / denom_y;
                if (std::isfinite(u) && std::isfinite(v)) {
                    out.u = std::clamp(u, 0.05f, 0.95f);
                    out.v = std::clamp(v, 0.05f, 0.95f);
                    out.valid = true;
                    return out;
                }
            }
        }
    }

    // Final generic 90-deg fallback if neither projection matrix nor OpenXR FOV is known yet.
    const float tx = gaze.x / -gaze.z;
    const float ty = gaze.y / -gaze.z;
    out.u = std::clamp(0.5f + 0.5f * tx, 0.05f, 0.95f);
    out.v = std::clamp(0.5f - 0.5f * ty, 0.05f, 0.95f);
    out.valid = true;
    return out;
}

// Dual-speed saccade-aware gaze filter with deadzone and blink hold.
struct GazeFilterState {
    bool initialized{};
    float u{0.5f};
    float v{0.5f};
    std::uint64_t last_tracked_ms{};
};

inline constexpr std::uint64_t kGazeBlinkHoldMs = 600u;

[[nodiscard]] inline EyeOpticalCenter filter_gaze_uv(
    GazeFilterState& state,
    float raw_u, float raw_v,
    bool tracked,
    float fallback_u, float fallback_v,
    float smoothing,
    std::uint64_t now_ms) noexcept {
    const float smooth = std::clamp(smoothing, 0.0f, 0.90f);
    if (!state.initialized) {
        state.initialized = true;
        state.u = tracked ? std::clamp(raw_u, 0.05f, 0.95f) : fallback_u;
        state.v = tracked ? std::clamp(raw_v, 0.05f, 0.95f) : fallback_v;
        if (tracked) state.last_tracked_ms = now_ms;
        return {state.u, state.v, true};
    }

    if (tracked && std::isfinite(raw_u) && std::isfinite(raw_v)) {
        state.last_tracked_ms = now_ms;
        const float tu = std::clamp(raw_u, 0.05f, 0.95f);
        const float tv = std::clamp(raw_v, 0.05f, 0.95f);
        const float du = tu - state.u;
        const float dv = tv - state.v;
        const float dist = std::hypot(du, dv);
        // Micro-jitter deadzone during fixation (scales with smoothing; 0 when smoothing == 0).
        const float deadzone = 0.005f * smooth;
        if (dist > deadzone) {
            // Smooth fixation at small displacements, instant snap on fast saccades (>= 0.08 UV).
            const float saccade_t = std::clamp((dist - 0.03f) / 0.05f, 0.0f, 1.0f);
            const float alpha_fix = 1.0f - smooth * 0.88f;
            const float alpha = alpha_fix + (0.94f - alpha_fix) * saccade_t;
            state.u += du * alpha;
            state.v += dv * alpha;
        }
        return {state.u, state.v, true};
    }

    // Blink hold: freeze last valid gaze position for up to 600 ms so blinks don't snap to center.
    if (state.last_tracked_ms != 0 && now_ms >= state.last_tracked_ms &&
        (now_ms - state.last_tracked_ms) <= kGazeBlinkHoldMs) {
        return {state.u, state.v, true};
    }

    // Tracking lost beyond blink window: smoothly drift back to the Fixed optical center.
    state.u += (fallback_u - state.u) * 0.12f;
    state.v += (fallback_v - state.v) * 0.12f;
    return {state.u, state.v, true};
}

// Compute the raw MV additive delta needed inside a zero-origin center crop when the crop
// origin moves by (dx_px, dy_px) = (curr_origin - prev_origin) between frames.
// NGX convention: prev_pos = curr_pos + raw_mv * mv_scale.
// Static pixel moves by -delta_origin in local crop coords, so prev - curr = +delta_origin.
[[nodiscard]] inline std::array<float, 2> compute_crop_shift_mv_delta(
    int dx_px, int dy_px, float mv_scale_x, float mv_scale_y) noexcept {
    float rx = 0.0f;
    float ry = 0.0f;
    if (dx_px != 0 && std::isfinite(mv_scale_x) && std::abs(mv_scale_x) > 1e-5f) {
        rx = static_cast<float>(dx_px) / mv_scale_x;
    }
    if (dy_px != 0 && std::isfinite(mv_scale_y) && std::abs(mv_scale_y) > 1e-5f) {
        ry = static_cast<float>(dy_px) / mv_scale_y;
    }
    return {rx, ry};
}

struct BoxParams {
    float center_width{0.45f};     // visible center box width fraction [0.20, 0.90]
    float center_height{0.45f};    // visible center box height fraction [0.20, 0.90]
    float offset_x{0.0f};          // horizontal offset [-0.25, 0.25], mirrored for right eye
    float offset_y{0.0f};          // vertical offset [-0.25, 0.25] (+ shifts down in UV)
    float transition{0.10f};       // feather band fraction of half-box [0.02, 0.25]
    float history_guard{0.06f};    // extra evaluated margin per side [0.0, 0.15]
    int periphery_scale{50};       // 25, 33, 50, 67, 75, or 100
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
    bool transformer_upgrade_over_cnn{}; // true when center is Transformer (J/K/L/M) over a fast CNN baseline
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
    const float theoretical_reduction = estimate_dlss_workload_reduction_pct(
        center_width, center_height, history_guard,
        center_preset, periphery_preset, periphery_scale);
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
        // When the foveated geometry saves significant work vs full-eye Transformer (>20%)
        // yet measured foveated time slightly exceeds a fast game baseline, the game's
        // original baseline was a lighter CNN model and the user is upgrading the fovea
        // to Transformer quality at a fraction of full-eye Transformer cost.
        if (saved_per_pass < 0.0f &&
            center_preset_is_transformer(center_preset) &&
            theoretical_reduction >= 20.0f &&
            baseline_ms < 1.50f) {
            out.transformer_upgrade_over_cnn = true;
        }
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

// Detects whether a single-eye DLSS evaluation is explicitly reading/writing the
// right-eye half of a side-by-side stereo atlas (Output, Color, Depth, or MV).
// Safe against DRS (which always starts at sub_x == 0): only a non-zero horizontal
// subrect offset (>= half the subrect width) triggers right-eye detection.
[[nodiscard]] inline bool subrects_indicate_right_eye(
    std::uint32_t o_sub_x, std::uint32_t out_w,
    std::uint32_t c_sub_x, std::uint32_t render_w,
    std::uint32_t d_sub_x, std::uint32_t m_sub_x, std::uint32_t mv_w) noexcept {
    if (o_sub_x > 0u && out_w > 0u && o_sub_x >= out_w / 2u) return true;
    if (c_sub_x > 0u && render_w > 0u && c_sub_x >= render_w / 2u) return true;
    if (d_sub_x > 0u && render_w > 0u && d_sub_x >= render_w / 2u) return true;
    if (m_sub_x > 0u && mv_w > 0u && m_sub_x >= mv_w / 2u) return true;
    return false;
}

} // namespace xrfg::foveated
