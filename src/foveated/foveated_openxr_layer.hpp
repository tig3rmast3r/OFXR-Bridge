#pragma once

#include "xrfg/foveated_dlss.hpp"
#include "xrfg/foveated_math.hpp"

#include <array>

namespace xrfg::foveated {

struct XrEyeGeometry {
    std::array<EyeOpticalCenter, 2> optical{};
    bool eye_tracking_supported{};
};

// Thread-safe snapshot of the latest OpenXR eye geometry captured by
// XR_APILAYER_OFXR_foveated.dll.
[[nodiscard]] XrEyeGeometry current_xr_eye_geometry() noexcept;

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
