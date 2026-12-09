#pragma once

#include "foveated_openxr_layer.hpp"
#include "xrfg/foveated_dlss.hpp"
#include "xrfg/foveated_math.hpp"

#include <dxgiformat.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_defs_dlssd.h>
#include <nvsdk_ngx_params.h>
#include <windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <share.h>
#include <string>
#include <vector>

namespace xrfg::foveated::common {

inline constexpr std::uint64_t kRetireDelayEvals = 8;
inline constexpr ULONGLONG kRebuildDebounceMs = 250;
inline constexpr std::size_t kTimingSampleCap = 24;
inline constexpr std::size_t kEvalIntervalCap = 48;

// Tracks per-source-handle eye binding so shared single-handle stereo games
// (e.g. REFramework / RE9 alternating eye 0 and eye 1 on one DLSS handle) keep
// both per-eye lanes alive instead of destroying and recreating sub-features
// on every eye alternation.
struct HandleEyeBinding {
    int last_eye{};
    bool explicit_seen{};
    std::uint8_t logged_mask{}; // bit 0 = eye 0 logged, bit 1 = eye 1 logged
    std::uint32_t out_w{};
    std::uint32_t out_h{};
    int first_explicit_eye{-1}; // first explicit eye bound on this handle (shared AFR lane anchor)
    bool shared_afr_logged{};
};

// Choose an eye slot (0 = Left, 1 = Right) for a newly observed single-eye DLSS
// handle when no explicit eye hint is available. Prefers an eye slot not already
// occupied by another live handle at the same output resolution so mid-session
// handle recreation (e.g. handle 5 released and replaced by handle 9 while handle 7
// stays alive on eye 1) never collides both eyes onto the same optical center.
template <typename BindingMap>
[[nodiscard]] inline int pick_auto_eye_slot(
    const BindingMap& bindings,
    std::uint32_t handle_id,
    std::uint32_t out_w,
    std::uint32_t out_h,
    int& next_auto_eye) noexcept {
    bool eye0_used = false;
    bool eye1_used = false;
    for (const auto& [other_id, b] : bindings) {
        if (other_id == handle_id) continue;
        if (b.out_w != out_w || b.out_h != out_h) continue;
        if (b.last_eye == 0) eye0_used = true;
        else if (b.last_eye == 1) eye1_used = true;
    }
    int chosen = 0;
    if (!eye0_used && eye1_used) {
        chosen = 0;
    } else if (eye0_used && !eye1_used) {
        chosen = 1;
    } else if (!eye0_used && !eye1_used) {
        chosen = 0;
    } else {
        chosen = next_auto_eye & 1;
    }
    next_auto_eye = (chosen + 1) & 1;
    return chosen;
}

// Infer physical eye (0 = Left, 1 = Right, -1 = unknown) directly from NGX
// ViewToClip matrix when supplied by the game (e.g. DLSS-RR / RE9).
[[nodiscard]] inline int infer_eye_from_ngx_params(
    const NVSDK_NGX_Parameter* caller_params,
    const XrEyeGeometry& xr_geom) noexcept {
    if (!caller_params) return -1;
    void* v2c = nullptr;
    if (!NVSDK_NGX_SUCCEED(caller_params->Get(NVSDK_NGX_Parameter_DLSS_VIEW_TO_CLIP_MATRIX, &v2c)) || !v2c) {
        return -1;
    }
    const EyeOpticalCenter left_oc = xr_geom.fov[0].valid
        ? optical_center_from_fov(xr_geom.fov[0].left, xr_geom.fov[0].right, xr_geom.fov[0].up, xr_geom.fov[0].down)
        : xr_geom.optical[0];
    const EyeOpticalCenter right_oc = xr_geom.fov[1].valid
        ? optical_center_from_fov(xr_geom.fov[1].left, xr_geom.fov[1].right, xr_geom.fov[1].up, xr_geom.fov[1].down)
        : xr_geom.optical[1];
    return infer_eye_from_projection_matrix(static_cast<const float*>(v2c), left_oc, right_oc);
}

// ---- Shared shader constant layouts (must match HLSL & SPIR-V) --------------

struct alignas(4) PackConstants {
    std::uint32_t dst_size[2]{};
    std::uint32_t src_color_origin[2]{};
    std::uint32_t src_depth_origin[2]{};
    std::uint32_t src_mv_origin[2]{};
    std::uint32_t src_bias_origin[2]{};
    std::uint32_t src_color_extent[2]{};
    std::uint32_t src_depth_extent[2]{};
    std::uint32_t src_mv_extent[2]{};
    std::uint32_t src_bias_extent[2]{};
    std::uint32_t src_color_max[2]{};
    std::uint32_t src_depth_max[2]{};
    std::uint32_t src_mv_max[2]{};
    std::uint32_t src_bias_max[2]{};
    float mv_delta[2]{};
    std::uint32_t flags{};
    std::uint32_t reserved0{};
};
static_assert(sizeof(PackConstants) == 30 * 4);

struct alignas(4) CompositeConstants {
    std::uint32_t eye_out_origin[2]{};
    std::uint32_t eye_out_size[2]{};
    float periph_uv_origin[2]{};
    float periph_uv_extent[2]{};
    float periph_uv_min[2]{};
    float periph_uv_max[2]{};
    float eval_uv_origin[2]{};
    float eval_uv_inv_size[2]{};
    float disp_bounds[4]{};
    float feather_uv[2]{};
    std::uint32_t debug_box{};
    std::uint32_t elliptical_mask{};
};
static_assert(sizeof(CompositeConstants) == 24 * 4);

// ---- DXGI format helpers (D3D11 / D3D12) ------------------------------------

[[nodiscard]] inline DXGI_FORMAT srv_format_for_color(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:     return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return fmt;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

[[nodiscard]] inline DXGI_FORMAT srv_format_for_depth(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_UNORM:
        return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R16_FLOAT:
        return DXGI_FORMAT_R16_FLOAT;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

[[nodiscard]] inline DXGI_FORMAT srv_format_for_mv(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R16G16_FLOAT:
        return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R16G16_SNORM:
        return DXGI_FORMAT_R16G16_SNORM;
    case DXGI_FORMAT_R16G16_UNORM:
        return DXGI_FORMAT_R16G16_UNORM;
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT:
        return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_SNORM:
        return DXGI_FORMAT_R16G16B16A16_SNORM;
    case DXGI_FORMAT_R16G16B16A16_UNORM:
        return DXGI_FORMAT_R16G16B16A16_UNORM;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
        return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R8G8_SNORM:
        return DXGI_FORMAT_R8G8_SNORM;
    case DXGI_FORMAT_R8G8_UNORM:
        return DXGI_FORMAT_R8G8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_SNORM:
        return DXGI_FORMAT_R8G8B8A8_SNORM;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

[[nodiscard]] inline DXGI_FORMAT srv_format_for_bias(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R8_UNORM:
        return DXGI_FORMAT_R8_UNORM;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT:
        return DXGI_FORMAT_R16_FLOAT;
    case DXGI_FORMAT_R16_UNORM:
        return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

[[nodiscard]] inline DXGI_FORMAT uav_format_for_output(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_UNORM:
        return DXGI_FORMAT_R16G16B16A16_UNORM;
    case DXGI_FORMAT_R11G11B10_FLOAT:
        return DXGI_FORMAT_R11G11B10_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
        return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

// Generic SRV/UAV format mapping for Ray Reconstruction auxiliary 2D G-buffers
// (albedo, normals, roughness, hit distances, ray directions, specular MV, masks).
[[nodiscard]] inline DXGI_FORMAT srv_uav_format_for_rr_aux(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:   return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_UNORM:   return DXGI_FORMAT_R16G16B16A16_UNORM;
    case DXGI_FORMAT_R16G16B16A16_SNORM:   return DXGI_FORMAT_R16G16B16A16_SNORM;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:   return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R11G11B10_FLOAT:      return DXGI_FORMAT_R11G11B10_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:    return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:  return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_SNORM:       return DXGI_FORMAT_R8G8B8A8_SNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:  return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT:         return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R16G16_FLOAT:         return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R16G16_UNORM:         return DXGI_FORMAT_R16G16_UNORM;
    case DXGI_FORMAT_R16G16_SNORM:         return DXGI_FORMAT_R16G16_SNORM;
    case DXGI_FORMAT_R8G8_TYPELESS:
    case DXGI_FORMAT_R8G8_UNORM:           return DXGI_FORMAT_R8G8_UNORM;
    case DXGI_FORMAT_R8G8_SNORM:           return DXGI_FORMAT_R8G8_SNORM;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:            return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT:            return DXGI_FORMAT_R16_FLOAT;
    case DXGI_FORMAT_R16_UNORM:            return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R16_SNORM:            return DXGI_FORMAT_R16_SNORM;
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R8_UNORM:             return DXGI_FORMAT_R8_UNORM;
    case DXGI_FORMAT_R8_SNORM:             return DXGI_FORMAT_R8_SNORM;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

struct RrAuxParamDesc {
    const char* resource_key;
    const char* subrect_x_key;
    const char* subrect_y_key;
};

inline constexpr std::array<RrAuxParamDesc, 26> kRrAuxParams{{
    {NVSDK_NGX_Parameter_DiffuseAlbedo, NVSDK_NGX_Parameter_DLSS_Input_DiffuseAlbedo_Subrect_Base_X, NVSDK_NGX_Parameter_DLSS_Input_DiffuseAlbedo_Subrect_Base_Y},
    {NVSDK_NGX_Parameter_SpecularAlbedo, NVSDK_NGX_Parameter_DLSS_Input_SpecularAlbedo_Subrect_Base_X, NVSDK_NGX_Parameter_DLSS_Input_SpecularAlbedo_Subrect_Base_Y},
    {NVSDK_NGX_Parameter_GBuffer_Normals, NVSDK_NGX_Parameter_DLSS_Input_Normals_Subrect_Base_X, NVSDK_NGX_Parameter_DLSS_Input_Normals_Subrect_Base_Y},
    {NVSDK_NGX_Parameter_GBuffer_Roughness, NVSDK_NGX_Parameter_DLSS_Input_Roughness_Subrect_Base_X, NVSDK_NGX_Parameter_DLSS_Input_Roughness_Subrect_Base_Y},
    {NVSDK_NGX_Parameter_GBuffer_SpecularMvec, nullptr, nullptr},
    {NVSDK_NGX_Parameter_GBuffer_Emissive, nullptr, nullptr},
    {NVSDK_NGX_Parameter_DLSSD_ReflectedAlbedo, NVSDK_NGX_Parameter_DLSSD_ReflectedAlbedo_Subrect_Base_X, NVSDK_NGX_Parameter_DLSSD_ReflectedAlbedo_Subrect_Base_Y},
    {NVSDK_NGX_Parameter_DLSSD_DiffuseHitDistance, NVSDK_NGX_Parameter_DLSSD_DiffuseHitDistance_Subrect_Base_X, NVSDK_NGX_Parameter_DLSSD_DiffuseHitDistance_Subrect_Base_Y},
    {NVSDK_NGX_Parameter_DLSSD_SpecularHitDistance, NVSDK_NGX_Parameter_DLSSD_SpecularHitDistance_Subrect_Base_X, NVSDK_NGX_Parameter_DLSSD_SpecularHitDistance_Subrect_Base_Y},
    {NVSDK_NGX_Parameter_DLSSD_DiffuseRayDirection, NVSDK_NGX_Parameter_DLSSD_DiffuseRayDirection_Subrect_Base_X, NVSDK_NGX_Parameter_DLSSD_DiffuseRayDirection_Subrect_Base_Y},
    {NVSDK_NGX_Parameter_DLSSD_SpecularRayDirection, NVSDK_NGX_Parameter_DLSSD_SpecularRayDirection_Subrect_Base_X, NVSDK_NGX_Parameter_DLSSD_SpecularRayDirection_Subrect_Base_Y},
    {NVSDK_NGX_Parameter_DLSSD_DiffuseRayDirectionHitDistance, NVSDK_NGX_Parameter_DLSSD_DiffuseRayDirectionHitDistance_Subrect_Base_X, NVSDK_NGX_Parameter_DLSSD_DiffuseRayDirectionHitDistance_Subrect_Base_Y},
    {NVSDK_NGX_Parameter_DLSSD_SpecularRayDirectionHitDistance, NVSDK_NGX_Parameter_DLSSD_SpecularRayDirectionHitDistance_Subrect_Base_X, NVSDK_NGX_Parameter_DLSSD_SpecularRayDirectionHitDistance_Subrect_Base_Y},
    {NVSDK_NGX_Parameter_DLSSD_ResponsivityMask, NVSDK_NGX_Parameter_DLSSD_ResponsivityMask_Subrect_Base_X, NVSDK_NGX_Parameter_DLSSD_ResponsivityMask_Subrect_Base_Y},
    {NVSDK_NGX_Parameter_DLSSD_Alpha, NVSDK_NGX_Parameter_DLSSD_Alpha_Subrect_Base_X, NVSDK_NGX_Parameter_DLSSD_Alpha_Subrect_Base_Y},
    {NVSDK_NGX_Parameter_DLSSD_ColorBeforeParticles, NVSDK_NGX_Parameter_DLSSD_ColorBeforeParticles_Subrect_Base_X, NVSDK_NGX_Parameter_DLSSD_ColorBeforeParticles_Subrect_Base_Y},
    {NVSDK_NGX_Parameter_DLSSD_ColorAfterParticles, NVSDK_NGX_Parameter_DLSSD_ColorAfterParticles_Subrect_Base_X, NVSDK_NGX_Parameter_DLSSD_ColorAfterParticles_Subrect_Base_Y},
    {NVSDK_NGX_Parameter_DLSSD_ColorBeforeTransparency, NVSDK_NGX_Parameter_DLSSD_ColorBeforeTransparency_Subrect_Base_X, NVSDK_NGX_Parameter_DLSSD_ColorBeforeTransparency_Subrect_Base_Y},
    {NVSDK_NGX_Parameter_DLSSD_ColorAfterTransparency, NVSDK_NGX_Parameter_DLSSD_ColorAfterTransparency_Subrect_Base_X, NVSDK_NGX_Parameter_DLSSD_ColorAfterTransparency_Subrect_Base_Y},
    {NVSDK_NGX_Parameter_DLSSD_ColorBeforeFog, NVSDK_NGX_Parameter_DLSSD_ColorBeforeFog_Subrect_Base_X, NVSDK_NGX_Parameter_DLSSD_ColorBeforeFog_Subrect_Base_Y},
    {NVSDK_NGX_Parameter_DLSSD_ColorAfterFog, NVSDK_NGX_Parameter_DLSSD_ColorAfterFog_Subrect_Base_X, NVSDK_NGX_Parameter_DLSSD_ColorAfterFog_Subrect_Base_Y},
    {NVSDK_NGX_Parameter_DLSSD_ScreenSpaceSubsurfaceScatteringGuide, NVSDK_NGX_Parameter_DLSSD_ScreenSpaceSubsurfaceScatteringGuide_Subrect_Base_X, NVSDK_NGX_Parameter_DLSSD_ScreenSpaceSubsurfaceScatteringGuide_Subrect_Base_Y},
    {NVSDK_NGX_Parameter_DLSSD_ScreenSpaceRefractionGuide, NVSDK_NGX_Parameter_DLSSD_ScreenSpaceRefractionGuide_Subrect_Base_X, NVSDK_NGX_Parameter_DLSSD_ScreenSpaceRefractionGuide_Subrect_Base_Y},
    {NVSDK_NGX_Parameter_DLSSD_DepthOfFieldGuide, NVSDK_NGX_Parameter_DLSSD_DepthOfFieldGuide_Subrect_Base_X, NVSDK_NGX_Parameter_DLSSD_DepthOfFieldGuide_Subrect_Base_Y},
    {NVSDK_NGX_Parameter_DLSS_TransparencyLayer, NVSDK_NGX_Parameter_DLSS_TransparencyLayer_Subrect_Base_X, NVSDK_NGX_Parameter_DLSS_TransparencyLayer_Subrect_Base_Y},
    {NVSDK_NGX_Parameter_DLSS_DisocclusionMask, NVSDK_NGX_Parameter_DLSS_DisocclusionMask_Subrect_Base_X, NVSDK_NGX_Parameter_DLSS_DisocclusionMask_Subrect_Base_Y},
}};
inline constexpr std::size_t kRrAuxCount = kRrAuxParams.size();

inline void apply_rr_preset_hints(NVSDK_NGX_Parameter* params, std::uint32_t ngx_rr_preset) noexcept {
    if (!params) return;
    params->Set(NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_DLAA, ngx_rr_preset);
    params->Set(NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_Quality, ngx_rr_preset);
    params->Set(NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_Balanced, ngx_rr_preset);
    params->Set(NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_Performance, ngx_rr_preset);
    params->Set(NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_UltraPerformance, ngx_rr_preset);
    params->Set(NVSDK_NGX_Parameter_RayReconstruction_Hint_Render_Preset_UltraQuality, ngx_rr_preset);
}

inline void copy_rr_create_params(NVSDK_NGX_Parameter* params, const SourceFeatureInfo& meta) noexcept {
    if (!params) return;
    params->Set(NVSDK_NGX_Parameter_DLSS_Denoise_Mode,
        meta.rr_params_known ? meta.rr_denoise_mode : static_cast<int>(NVSDK_NGX_DLSS_Denoise_Mode_DLUnified));
    params->Set(NVSDK_NGX_Parameter_DLSS_Roughness_Mode,
        meta.rr_params_known ? meta.rr_roughness_mode : static_cast<std::uint32_t>(NVSDK_NGX_DLSS_Roughness_Mode_Unpacked));
    params->Set(NVSDK_NGX_Parameter_Use_HW_Depth,
        meta.rr_params_known ? meta.rr_use_hw_depth : static_cast<std::uint32_t>(NVSDK_NGX_DLSS_Depth_Type_HW));
}

inline void set_zero_rr_subrects(NVSDK_NGX_Parameter* dst) noexcept {
    if (!dst) return;
    for (const auto& aux : kRrAuxParams) {
        if (aux.subrect_x_key) dst->Set(aux.subrect_x_key, 0u);
        if (aux.subrect_y_key) dst->Set(aux.subrect_y_key, 0u);
    }
}

inline void copy_rr_matrices(
    NVSDK_NGX_Parameter* dst,
    const NVSDK_NGX_Parameter* src,
    float crop_u0, float crop_v0, float crop_u1, float crop_v1,
    bool apply_crop,
    float out_view_to_clip[16]) noexcept {
    if (!dst || !src) return;
    void* w2v = nullptr;
    if (NVSDK_NGX_SUCCEED(src->Get(NVSDK_NGX_Parameter_DLSS_WORLD_TO_VIEW_MATRIX, &w2v)) && w2v) {
        dst->Set(NVSDK_NGX_Parameter_DLSS_WORLD_TO_VIEW_MATRIX, w2v);
    }
    void* v2c = nullptr;
    if (NVSDK_NGX_SUCCEED(src->Get(NVSDK_NGX_Parameter_DLSS_VIEW_TO_CLIP_MATRIX, &v2c)) && v2c) {
        if (apply_crop && out_view_to_clip) {
            crop_projection_matrix_for_subrect(
                static_cast<const float*>(v2c), crop_u0, crop_v0, crop_u1, crop_v1, out_view_to_clip);
            dst->Set(NVSDK_NGX_Parameter_DLSS_VIEW_TO_CLIP_MATRIX, static_cast<void*>(out_view_to_clip));
        } else {
            dst->Set(NVSDK_NGX_Parameter_DLSS_VIEW_TO_CLIP_MATRIX, v2c);
        }
    }
}

// ---- NGX parameter helpers --------------------------------------------------

struct NgxParamApi {
    using GetCapFn = NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter**);
    using AllocFn = NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter**);
    using DestroyFn = NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter*);

    const char* get_cap_name{};
    const char* alloc_name{};
    const char* destroy_name{};
    GetCapFn get_cap{};
    AllocFn alloc{};
    DestroyFn destroy{};

    bool resolve() noexcept {
        if ((get_cap || alloc) && destroy) return true;
        const HMODULE core = GetModuleHandleW(L"_nvngx.dll");
        if (!core) return false;
        if (get_cap_name) get_cap = reinterpret_cast<GetCapFn>(GetProcAddress(core, get_cap_name));
        if (alloc_name) alloc = reinterpret_cast<AllocFn>(GetProcAddress(core, alloc_name));
        if (destroy_name) destroy = reinterpret_cast<DestroyFn>(GetProcAddress(core, destroy_name));
        return (get_cap || alloc) && destroy;
    }

    NVSDK_NGX_Parameter* allocate() noexcept {
        if (!resolve()) return nullptr;
        NVSDK_NGX_Parameter* params = nullptr;
        if (get_cap && NVSDK_NGX_SUCCEED(get_cap(&params)) && params) return params;
        params = nullptr;
        if (alloc && NVSDK_NGX_SUCCEED(alloc(&params)) && params) return params;
        return nullptr;
    }

    void release(NVSDK_NGX_Parameter* params) noexcept {
        if (params && destroy) destroy(params);
    }
};

template <class T>
[[nodiscard]] inline bool try_get(const NVSDK_NGX_Parameter* p, const char* name, T& out) noexcept {
    if (!p) return false;
    T value{};
    if (NVSDK_NGX_FAILED(p->Get(name, &value))) return false;
    out = value;
    return true;
}

template <class T>
[[nodiscard]] inline T get_or(const NVSDK_NGX_Parameter* p, const char* name, T fallback = {}) noexcept {
    T value = fallback;
    if (p) static_cast<void>(p->Get(name, &value));
    return value;
}

[[nodiscard]] inline int infer_perf_quality(std::uint32_t in_w, std::uint32_t out_w) noexcept {
    if (out_w == 0) return NVSDK_NGX_PerfQuality_Value_MaxQuality;
    const float ratio = static_cast<float>(in_w) / static_cast<float>(out_w);
    if (ratio >= 0.95f) return NVSDK_NGX_PerfQuality_Value_DLAA;
    if (ratio >= 0.62f) return NVSDK_NGX_PerfQuality_Value_MaxQuality;
    if (ratio >= 0.54f) return NVSDK_NGX_PerfQuality_Value_Balanced;
    if (ratio >= 0.45f) return NVSDK_NGX_PerfQuality_Value_MaxPerf;
    return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
}

inline void apply_preset_hints(NVSDK_NGX_Parameter* params, std::uint32_t ngx_preset) noexcept {
    if (!params) return;
    params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, ngx_preset);
    params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, ngx_preset);
    params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, ngx_preset);
    params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, ngx_preset);
    params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, ngx_preset);
    params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality, ngx_preset);
}

inline void copy_eval_scalars_common(
    NVSDK_NGX_Parameter* dst,
    const NVSDK_NGX_Parameter* src,
    float mv_scale_mult_x,
    float mv_scale_mult_y,
    float jitter_mult_x,
    float jitter_mult_y,
    bool force_reset) noexcept {
    const float jx = get_or<float>(src, NVSDK_NGX_Parameter_Jitter_Offset_X, 0.0f) * jitter_mult_x;
    const float jy = get_or<float>(src, NVSDK_NGX_Parameter_Jitter_Offset_Y, 0.0f) * jitter_mult_y;
    const float mx = get_or<float>(src, NVSDK_NGX_Parameter_MV_Scale_X, 1.0f) * mv_scale_mult_x;
    const float my = get_or<float>(src, NVSDK_NGX_Parameter_MV_Scale_Y, 1.0f) * mv_scale_mult_y;
    const int reset = force_reset ? 1 : get_or<int>(src, NVSDK_NGX_Parameter_Reset, 0);

    dst->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, jx);
    dst->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, jy);
    dst->Set(NVSDK_NGX_Parameter_MV_Scale_X, mx);
    dst->Set(NVSDK_NGX_Parameter_MV_Scale_Y, my);
    dst->Set(NVSDK_NGX_Parameter_Reset, reset);

    float fval{};
    if (try_get(src, NVSDK_NGX_Parameter_Sharpness, fval))
        dst->Set(NVSDK_NGX_Parameter_Sharpness, fval);
    if (try_get(src, NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, fval))
        dst->Set(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, fval);
    if (try_get(src, NVSDK_NGX_Parameter_DLSS_Pre_Exposure, fval))
        dst->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, fval);
    if (try_get(src, NVSDK_NGX_Parameter_DLSS_Exposure_Scale, fval))
        dst->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, fval);

    int ival{};
    if (try_get(src, NVSDK_NGX_Parameter_TonemapperType, ival))
        dst->Set(NVSDK_NGX_Parameter_TonemapperType, ival);
    if (try_get(src, NVSDK_NGX_Parameter_DLSS_Indicator_Invert_X_Axis, ival))
        dst->Set(NVSDK_NGX_Parameter_DLSS_Indicator_Invert_X_Axis, ival);
    if (try_get(src, NVSDK_NGX_Parameter_DLSS_Indicator_Invert_Y_Axis, ival))
        dst->Set(NVSDK_NGX_Parameter_DLSS_Indicator_Invert_Y_Axis, ival);
}

inline void set_zero_subrects(
    NVSDK_NGX_Parameter* dst,
    std::uint32_t render_w,
    std::uint32_t render_h) noexcept {
    dst->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, 0u);
    dst->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, 0u);
    dst->Set(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, 0u);
    dst->Set(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, 0u);
    dst->Set(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, 0u);
    dst->Set(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y, 0u);
    dst->Set(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_X, 0u);
    dst->Set(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_Y, 0u);
    dst->Set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X, 0u);
    dst->Set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y, 0u);
    dst->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, render_w);
    dst->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, render_h);
}

// ---- Read-only NVAPI DRS DLSS SR preset override detector (cached once) -----

[[nodiscard]] inline bool detect_driver_dlss_sr_override_cached() noexcept {
    static const bool detected = []() noexcept -> bool {
        constexpr std::uint32_t kSrOverride = 0x10E41E01u;
        constexpr std::uint32_t kSrPresetOverride = 0x10E41DF3u;
        constexpr std::size_t kStrLen = 2048;
        struct Setting {
            std::uint32_t version;
            wchar_t name[kStrLen];
            std::uint32_t id, type, location, predefined, valid;
            union { std::uint32_t dword; unsigned char storage[4100]; } def_val, cur_val;
        };
        struct Application {
            std::uint32_t version, predefined;
            wchar_t name[kStrLen], friendly[kStrLen], launcher[kStrLen];
        };
        static_assert(sizeof(Setting) == 12320 && sizeof(Application) == 12296);

        HMODULE nvapi = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!nvapi) return false;
        using QueryFn = void*(__cdecl*)(std::uint32_t);
        auto query = reinterpret_cast<QueryFn>(GetProcAddress(nvapi, "nvapi_QueryInterface"));
        if (!query) { FreeLibrary(nvapi); return false; }

        auto init = reinterpret_cast<int(__cdecl*)()>(query(0x0150E828u));
        auto unload = reinterpret_cast<int(__cdecl*)()>(query(0xD22BDD7Eu));
        auto create_sess = reinterpret_cast<int(__cdecl*)(void**)>(query(0x0694D52Eu));
        auto destroy_sess = reinterpret_cast<int(__cdecl*)(void*)>(query(0xDAD9CFF8u));
        auto load_sess = reinterpret_cast<int(__cdecl*)(void*)>(query(0x375DBD6Bu));
        auto get_base = reinterpret_cast<int(__cdecl*)(void*, void**)>(query(0xDA8466A0u));
        auto find_app = reinterpret_cast<int(__cdecl*)(void*, const wchar_t*, void**, Application*)>(query(0xEEE566B2u));
        auto get_set = reinterpret_cast<int(__cdecl*)(void*, void*, std::uint32_t, Setting*)>(query(0x73BF8338u));

        bool found = false;
        if (init && unload && create_sess && destroy_sess && load_sess && get_set && init() == 0) {
            void* session = nullptr;
            if (create_sess(&session) == 0 && session) {
                if (load_sess(session) == 0) {
                    auto check_profile = [&](void* profile) {
                        if (!profile) return;
                        auto check_key = [&](std::uint32_t key) -> std::uint32_t {
                            auto s = std::make_unique<Setting>();
                            s->version = static_cast<std::uint32_t>(sizeof(Setting)) | (1u << 16);
                            if (get_set(session, profile, key, s.get()) == 0 && s->type == 0) {
                                return s->cur_val.dword;
                            }
                            return 0u;
                        };
                        if (check_key(kSrOverride) != 0u || check_key(kSrPresetOverride) != 0u) {
                            found = true;
                        }
                    };
                    if (get_base) {
                        void* base_profile = nullptr;
                        if (get_base(session, &base_profile) == 0) check_profile(base_profile);
                    }
                    if (!found && find_app) {
                        wchar_t exe[MAX_PATH]{};
                        if (GetModuleFileNameW(nullptr, exe, MAX_PATH) > 0) {
                            const wchar_t* name = wcsrchr(exe, L'\\');
                            name = name ? name + 1 : exe;
                            void* app_profile = nullptr;
                            auto app = std::make_unique<Application>();
                            app->version = static_cast<std::uint32_t>(sizeof(Application)) | (1u << 16);
                            if (find_app(session, name, &app_profile, app.get()) == 0) {
                                check_profile(app_profile);
                            }
                        }
                    }
                }
                destroy_sess(session);
            }
            unload();
        }
        FreeLibrary(nvapi);
        return found;
    }();
    return detected;
}

// ---- P25 GPU timing & trimmed-mean evaluation interval tracker --------------

struct P25TimingTracker {
    std::uint32_t render_w{};
    std::uint32_t render_h{};
    std::uint32_t out_w{};
    std::uint32_t out_h{};
    bool baseline_valid{};
    bool foveated_valid{};
    float baseline_ms{};
    float foveated_ms{};
    std::uint32_t baseline_queued{};
    std::uint32_t baseline_calibrate_attempts{};
    std::deque<float> baseline_samples;
    std::deque<float> foveated_samples;

    std::int64_t last_eval_qpc{};
    std::int64_t qpc_freq{};
    float eval_interval_ms{};
    std::deque<float> interval_samples;

    static float lower_quartile_ms(const std::deque<float>& samples) noexcept {
        if (samples.empty()) return 0.0f;
        std::array<float, kTimingSampleCap> sorted{};
        const std::size_t n = (std::min)(samples.size(), sorted.size());
        for (std::size_t i = 0; i < n; ++i) sorted[i] = samples[i];
        std::sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(n));
        return sorted[n / 4u];
    }

    void reset_all() noexcept {
        baseline_valid = false;
        foveated_valid = false;
        baseline_ms = 0.0f;
        foveated_ms = 0.0f;
        baseline_queued = 0;
        baseline_calibrate_attempts = 0;
        baseline_samples.clear();
        foveated_samples.clear();
    }

    void reset_foveated() noexcept {
        foveated_valid = false;
        foveated_ms = 0.0f;
        foveated_samples.clear();
    }

    void ensure_resolution(std::uint32_t rw, std::uint32_t rh, std::uint32_t ow, std::uint32_t oh) noexcept {
        if (render_w == rw && render_h == rh && out_w == ow && out_h == oh) return;
        render_w = rw;
        render_h = rh;
        out_w = ow;
        out_h = oh;
        reset_all();
    }

    void push_sample(bool is_baseline, float ms) noexcept {
        if (!(ms > 0.01f && ms < 250.0f)) return;
        if (is_baseline) {
            baseline_samples.push_back(ms);
            if (baseline_samples.size() > kTimingSampleCap) baseline_samples.pop_front();
            baseline_ms = lower_quartile_ms(baseline_samples);
            baseline_valid = true;
        } else {
            foveated_samples.push_back(ms);
            if (foveated_samples.size() > kTimingSampleCap) foveated_samples.pop_front();
            foveated_ms = lower_quartile_ms(foveated_samples);
            foveated_valid = true;
        }
    }

    void record_eval_interval() noexcept {
        if (qpc_freq == 0) {
            LARGE_INTEGER f{};
            QueryPerformanceFrequency(&f);
            qpc_freq = f.QuadPart > 0 ? f.QuadPart : 10000000LL;
        }
        LARGE_INTEGER now{};
        QueryPerformanceCounter(&now);
        if (last_eval_qpc != 0 && now.QuadPart > last_eval_qpc) {
            const float dt_ms = static_cast<float>(
                static_cast<double>(now.QuadPart - last_eval_qpc) * 1000.0 /
                static_cast<double>(qpc_freq));
            if (dt_ms >= 2.0f && dt_ms <= 200.0f) {
                interval_samples.push_back(dt_ms);
                if (interval_samples.size() > kEvalIntervalCap) interval_samples.pop_front();
                std::array<float, kEvalIntervalCap> sorted{};
                const std::size_t n = (std::min)(interval_samples.size(), sorted.size());
                for (std::size_t i = 0; i < n; ++i) sorted[i] = interval_samples[i];
                std::sort(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(n));
                const std::size_t trim = n / 6u;
                double sum = 0.0;
                std::size_t count = 0;
                for (std::size_t i = trim; i < n - trim; ++i) {
                    sum += static_cast<double>(sorted[i]);
                    ++count;
                }
                if (count > 0) eval_interval_ms = static_cast<float>(sum / static_cast<double>(count));
            }
        }
        last_eval_qpc = now.QuadPart;
    }
};

// ---- Debounced per-lane gaze & layout resolver ------------------------------

struct LaneDebounceState {
    float committed_width{0.45f};
    float committed_height{0.45f};
    float committed_guard{0.06f};
    int committed_center_preset{4};
    int committed_periph_preset{2};
    int committed_periph_scale{50};
    bool has_committed{};
    bool change_pending{};
    ULONGLONG pending_change_since{};

    GazeFilterState gaze_filter{};
    EyeFoveatedLayout prev_layout{};
    bool has_prev_layout{};
};

struct ResolvedEyePlan {
    EyeFoveatedLayout layout{};
    float mv_delta_render_x{};
    float mv_delta_render_y{};
    float mv_delta_full_x{};
    float mv_delta_full_y{};
    bool eye_tracking_active{};
    float gaze_u{0.5f};
    float gaze_v{0.5f};
    bool committed_rebuilt{};
};

[[nodiscard]] inline ResolvedEyePlan resolve_eye_plan(
    LaneDebounceState& lane,
    const RuntimeConfig& cfg,
    const SourceFeatureInfo& meta,
    const XrEyeGeometry& xr_geom,
    std::uint32_t c_sub_x, std::uint32_t c_sub_y,
    std::uint32_t render_w, std::uint32_t render_h,
    std::uint32_t o_sub_x, std::uint32_t o_sub_y,
    std::uint32_t out_w, std::uint32_t out_h,
    int eye_idx, int eye_count,
    float mv_scale_x,
    float mv_scale_y,
    bool force_reset,
    ULONGLONG now_ms) noexcept {
    ResolvedEyePlan plan{};

    const bool rebuild_param_differs =
        !lane.has_committed ||
        std::fabs(lane.committed_width - cfg.center_width) > 0.001f ||
        std::fabs(lane.committed_height - cfg.center_height) > 0.001f ||
        std::fabs(lane.committed_guard - cfg.history_guard) > 0.001f ||
        lane.committed_center_preset != cfg.center_preset ||
        lane.committed_periph_preset != cfg.periphery_preset ||
        lane.committed_periph_scale != cfg.periphery_scale;

    if (!lane.has_committed) {
        lane.has_committed = true;
        lane.committed_width = cfg.center_width;
        lane.committed_height = cfg.center_height;
        lane.committed_guard = cfg.history_guard;
        lane.committed_center_preset = cfg.center_preset;
        lane.committed_periph_preset = cfg.periphery_preset;
        lane.committed_periph_scale = cfg.periphery_scale;
        lane.change_pending = false;
    } else if (rebuild_param_differs) {
        if (!lane.change_pending) {
            lane.change_pending = true;
            lane.pending_change_since = now_ms;
        } else if (now_ms >= lane.pending_change_since &&
                   (now_ms - lane.pending_change_since) >= kRebuildDebounceMs) {
            lane.committed_width = cfg.center_width;
            lane.committed_height = cfg.center_height;
            lane.committed_guard = cfg.history_guard;
            lane.committed_center_preset = cfg.center_preset;
            lane.committed_periph_preset = cfg.periphery_preset;
            lane.committed_periph_scale = cfg.periphery_scale;
            lane.change_pending = false;
            plan.committed_rebuilt = true;
        }
    } else {
        lane.change_pending = false;
    }

    const int geom_eye = cfg.swap_eyes ? (eye_idx ^ 1) : eye_idx;
    const bool dynamic_mode = (cfg.mode == 1);
    BoxParams bp{};
    bp.center_width = lane.committed_width;
    bp.center_height = lane.committed_height;
    bp.offset_x = dynamic_mode ? 0.0f : (cfg.swap_eyes ? -cfg.offset_x : cfg.offset_x);
    bp.offset_y = dynamic_mode ? 0.0f : cfg.offset_y;
    bp.transition = cfg.transition;
    bp.history_guard = lane.committed_guard;
    bp.periphery_scale = lane.committed_periph_scale;
    bp.use_optical_center = dynamic_mode ? true : cfg.use_optical_center;

    EyeOpticalCenter fixed_optical{};
    if (meta.dlss_optical_valid) {
        fixed_optical = {meta.dlss_optical_u, meta.dlss_optical_v, true};
    } else if (meta.luke_detected) {
        fixed_optical = {0.5f, 0.5f, true};
    } else {
        fixed_optical = xr_geom.optical[static_cast<std::size_t>(geom_eye)];
    }
    const float fb_u = (cfg.use_optical_center && fixed_optical.valid) ? fixed_optical.u : 0.5f;
    const float fb_v = (cfg.use_optical_center && fixed_optical.valid) ? fixed_optical.v : 0.5f;

    EyeOpticalCenter eye_optical = fixed_optical;
    if (dynamic_mode) {
        const bool fresh_tracked =
            xr_geom.gaze.valid && xr_geom.gaze.tracked &&
            xr_geom.gaze_sample_ms != 0 && now_ms >= xr_geom.gaze_sample_ms &&
            (now_ms - xr_geom.gaze_sample_ms) <= kGazeBlinkHoldMs;
        EyeProjectionInfo dlss_proj{};
        dlss_proj.optical_valid = meta.dlss_optical_valid;
        dlss_proj.optical_u = meta.dlss_optical_u;
        dlss_proj.optical_v = meta.dlss_optical_v;
        dlss_proj.focal_valid = meta.dlss_focal_valid;
        dlss_proj.focal_x = meta.dlss_focal_x;
        dlss_proj.focal_y = meta.dlss_focal_y;

        EyeOpticalCenter raw_gaze{};
        if (fresh_tracked) {
            raw_gaze = project_gaze_to_eye_uv(
                xr_geom.gaze,
                xr_geom.fov[static_cast<std::size_t>(geom_eye)],
                xr_geom.eye_orient_view[static_cast<std::size_t>(geom_eye)],
                xr_geom.eye_orient_valid,
                meta.luke_detected,
                dlss_proj);
        }
        const EyeOpticalCenter filtered = filter_gaze_uv(
            lane.gaze_filter,
            raw_gaze.u, raw_gaze.v,
            fresh_tracked && raw_gaze.valid,
            fb_u, fb_v,
            cfg.gaze_smoothing,
            now_ms);
        eye_optical.u = std::clamp(filtered.u + std::clamp(cfg.offset_x, -0.25f, 0.25f), 0.05f, 0.95f);
        eye_optical.v = std::clamp(filtered.v + std::clamp(cfg.offset_y, -0.25f, 0.25f), 0.05f, 0.95f);
        eye_optical.valid = true;

        const bool live_lock =
            xr_geom.gaze.valid && xr_geom.gaze_sample_ms != 0 &&
            now_ms >= xr_geom.gaze_sample_ms &&
            (now_ms - xr_geom.gaze_sample_ms) <= kGazeBlinkHoldMs;
        plan.eye_tracking_active = live_lock;
        plan.gaze_u = eye_optical.u;
        plan.gaze_v = eye_optical.v;
    } else {
        lane.gaze_filter = GazeFilterState{};
        plan.gaze_u = fb_u;
        plan.gaze_v = fb_v;
    }

    const auto& eye_sub = xr_geom.sub_image[static_cast<std::size_t>(geom_eye)];
    const std::uint32_t eye_out_w = (eye_count == 2) ? (out_w / 2u) : out_w;
    if (!meta.luke_detected && !meta.dlss_optical_valid &&
        buffer_uses_sub_image_crop(eye_out_w, out_h, eye_sub)) {
        if (!dynamic_mode) {
            eye_optical = {fb_u, fb_v, true};
        }
        eye_optical = map_fov_uv_to_eye_buffer(eye_optical, eye_sub);
        const float su = eye_sub.u1 - eye_sub.u0;
        const float sv = eye_sub.v1 - eye_sub.v0;
        bp.center_width *= su;
        bp.center_height *= sv;
        bp.offset_x *= su;
        bp.offset_y *= sv;
        bp.use_optical_center = true;
    }

    plan.layout = compute_eye_layout(
        c_sub_x, c_sub_y, render_w, render_h,
        o_sub_x, o_sub_y, out_w, out_h,
        eye_idx, eye_count,
        eye_optical,
        bp);

    if (plan.layout.valid && lane.has_prev_layout && !force_reset &&
        lane.prev_layout.center_render_w == plan.layout.center_render_w &&
        lane.prev_layout.center_render_h == plan.layout.center_render_h &&
        lane.prev_layout.center_out_w == plan.layout.center_out_w &&
        lane.prev_layout.center_out_h == plan.layout.center_out_h) {
        const int dx_r = static_cast<int>(plan.layout.center_render_x) - static_cast<int>(lane.prev_layout.center_render_x);
        const int dy_r = static_cast<int>(plan.layout.center_render_y) - static_cast<int>(lane.prev_layout.center_render_y);
        const auto d_r = compute_crop_shift_mv_delta(dx_r, dy_r, mv_scale_x, mv_scale_y);
        plan.mv_delta_render_x = d_r[0];
        plan.mv_delta_render_y = d_r[1];

        const int prev_ox = static_cast<int>(std::lround(lane.prev_layout.eval_u0 * lane.prev_layout.eye_output_w));
        const int prev_oy = static_cast<int>(std::lround(lane.prev_layout.eval_v0 * lane.prev_layout.eye_output_h));
        const int curr_ox = static_cast<int>(std::lround(plan.layout.eval_u0 * plan.layout.eye_output_w));
        const int curr_oy = static_cast<int>(std::lround(plan.layout.eval_v0 * plan.layout.eye_output_h));
        const auto d_f = compute_crop_shift_mv_delta(curr_ox - prev_ox, curr_oy - prev_oy, mv_scale_x, mv_scale_y);
        plan.mv_delta_full_x = d_f[0];
        plan.mv_delta_full_y = d_f[1];
    }

    return plan;
}

// ---- Optional diagnostics file logger ---------------------------------------

struct FoveatedDiagLog {
    FILE* file{};
    bool enabled{};

    void open_if_needed(const wchar_t* filename) noexcept {
        if (!enabled || file) return;
        wchar_t local_app[MAX_PATH]{};
        if (GetEnvironmentVariableW(L"LOCALAPPDATA", local_app, MAX_PATH) == 0) return;
        std::wstring dir = std::wstring(local_app) + L"\\ofxr-bridge";
        CreateDirectoryW(dir.c_str(), nullptr);
        dir += L"\\RuntimeLayer";
        CreateDirectoryW(dir.c_str(), nullptr);
        dir += L"\\foveated";
        CreateDirectoryW(dir.c_str(), nullptr);
        const std::wstring path = dir + L"\\" + filename;
        file = _wfsopen(path.c_str(), L"a", _SH_DENYNO);
    }

    void close() noexcept {
        if (file) {
            std::fclose(file);
            file = nullptr;
        }
    }

    void log(const wchar_t* filename, const char* tag,
             std::uint64_t a = 0, std::uint64_t b = 0, std::uint64_t c = 0) noexcept {
        if (!enabled) return;
        open_if_needed(filename);
        if (!file) return;
        std::fprintf(file, "[pid=%lu t=%llu] %s a=%llu b=%llu c=%llu\n",
            static_cast<unsigned long>(GetCurrentProcessId()),
            static_cast<unsigned long long>(GetTickCount64()),
            tag ? tag : "event",
            static_cast<unsigned long long>(a),
            static_cast<unsigned long long>(b),
            static_cast<unsigned long long>(c));
        std::fflush(file);
    }
};

} // namespace xrfg::foveated::common
