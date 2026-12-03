#pragma once

#include "xrfg/foveated_dlss.hpp"
#include "xrfg/foveated_math.hpp"

#include <array>
#include <cstdint>

namespace xrfg::foveated {

struct XrEyeGeometry {
    std::array<EyeOpticalCenter, 2> optical{};
    std::array<EyeFovAngles, 2> fov{};
    // Static orientation of each eye relative to VIEW space (identity on parallel HMDs,
    // yaw-rotated on canted HMDs like Pimax). Stored as {x, y, z, w}.
    std::array<std::array<float, 4>, 2> eye_orient_view{{{0.0f, 0.0f, 0.0f, 1.0f}, {0.0f, 0.0f, 0.0f, 1.0f}}};
    bool eye_orient_valid{};
    bool eye_tracking_supported{};
    GazeRay gaze{};
    std::uint64_t gaze_sample_ms{};
};

// Thread-safe snapshot of the latest OpenXR eye geometry & live gaze captured by
// XR_APILAYER_OFXR_foveated.dll.
[[nodiscard]] XrEyeGeometry current_xr_eye_geometry() noexcept;

// Called by d3d12_configure to enable/disable live XR_EXT_eye_gaze_interaction polling.
void set_eye_tracking_requested(bool requested) noexcept;

// Implemented in d3d12_foveated_dlss.cpp; bridged into the exported ApiV1.
void d3d12_configure(const RuntimeConfig* config) noexcept;
void d3d12_query_status(RuntimeTelemetry* out) noexcept;
void d3d12_on_create(const SourceFeatureInfo* info) noexcept;
void d3d12_on_release(std::uint32_t handle_id) noexcept;
bool d3d12_evaluate(
    ID3D12GraphicsCommandList* list,
    const SourceFeatureInfo* info,
    const NVSDK_NGX_Parameter* caller_params,
    const D3D12NgxDispatch* ngx,
    int* out_ngx_result) noexcept;
int d3d12_begin_baseline_timing(
    ID3D12GraphicsCommandList* list,
    const SourceFeatureInfo* info,
    const NVSDK_NGX_Parameter* caller_params) noexcept;
void d3d12_end_baseline_timing(
    ID3D12GraphicsCommandList* list,
    int slot_token) noexcept;
void d3d12_shutdown() noexcept;

} // namespace xrfg::foveated
