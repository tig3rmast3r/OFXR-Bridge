#pragma once
#include <dxgiformat.h>
#include <cstdint>

namespace xrfg {
enum class D3D12OpticalFlowInputEncoding {
    reference_linear,
    perceptual_srgb,
};

// The owner preserves legacy 0.2.1's color processing for comparisons. The
// existing NVIDIA new route (0.3.0) receives D17; this is route policy, not an
// old implementation retained as a safety fallback or a new user toggle.
[[nodiscard]] constexpr D3D12OpticalFlowInputEncoding flow_encoding_for_route(
    bool nvidia_new_route) noexcept {
    return nvidia_new_route ? D3D12OpticalFlowInputEncoding::perceptual_srgb
                           : D3D12OpticalFlowInputEncoding::reference_linear;
}

// Perceptual sRGB flow packing (0.2 V416 / 08bcfc40) applies to every modern
// optical-flow route: FidelityFX (whose dispatch declares SRGB transfer),
// Independent Pacing (which maps NVIDIA to backend 1 internally), and the
// NVIDIA 0.3.0 / 0.2.13 routes (backend >= 2). Only serial-pacing legacy
// NVIDIA 0.2.1 retains reference_linear.
[[nodiscard]] constexpr D3D12OpticalFlowInputEncoding flow_encoding_for_session(
    bool fidelity_fx, bool independent_pacing, bool nvidia_new_route) noexcept {
    return flow_encoding_for_route(fidelity_fx || independent_pacing || nvidia_new_route);
}

// Independent Pacing collapses NVIDIA OpticalFlow/Hybrid to backend 1 for
// pacing policy; restore NVIDIA's 0.3.0 grayscale + pose-compensated input
// there while leaving serial-pacing legacy NVIDIA 0.2.1 untouched.
[[nodiscard]] constexpr bool nvidia_enhanced_flow_input(
    bool independent_pacing, bool nvidia_new_route) noexcept {
    return independent_pacing || nvidia_new_route;
}

// Bit 0 and bits 8-23 keep their existing repeat/fraction meaning. The shared
// CPU/HLSL constant layout does not grow. UNORM/float inputs remain unchanged.
[[nodiscard]] constexpr std::uint32_t flow_input_flags(
    DXGI_FORMAT view_format, D3D12OpticalFlowInputEncoding encoding) noexcept {
    return encoding == D3D12OpticalFlowInputEncoding::perceptual_srgb &&
        (view_format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
         view_format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) ? 2U : 0U;
}
} // namespace xrfg
