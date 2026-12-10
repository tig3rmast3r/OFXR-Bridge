#pragma once

#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>

namespace xrfg::foveated {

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

struct FoveatedPipelines {
    Microsoft::WRL::ComPtr<ID3D12RootSignature> pack_rs;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pack_center_pso;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pack_mv_full_pso;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> downsample_periph_pso;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> pack_aux_pso;

    Microsoft::WRL::ComPtr<ID3D12RootSignature> composite_rs;
    Microsoft::WRL::ComPtr<ID3D12PipelineState> composite_pso;

    [[nodiscard]] bool valid() const noexcept {
        return pack_rs && pack_center_pso && pack_mv_full_pso &&
               downsample_periph_pso && pack_aux_pso && composite_rs && composite_pso;
    }
};

// Creates root signatures and compute PSOs on `device` from the FXC-compiled shaders.
[[nodiscard]] HRESULT create_foveated_pipelines(
    ID3D12Device* device,
    FoveatedPipelines& out) noexcept;

} // namespace xrfg::foveated
