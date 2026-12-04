#pragma once

#include "foveated_engine_common.hpp"

#include <d3d11.h>
#include <wrl/client.h>

#include <cstdint>

namespace xrfg::foveated {

struct FoveatedD3D11Pipelines {
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> pack_center_cs;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> pack_mv_full_cs;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> downsample_periph_cs;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> pack_aux_cs;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> composite_cs;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> linear_clamp_sampler;
    Microsoft::WRL::ComPtr<ID3D11Buffer> pack_cb;
    Microsoft::WRL::ComPtr<ID3D11Buffer> composite_cb;

    [[nodiscard]] bool valid() const noexcept {
        return pack_center_cs && pack_mv_full_cs && downsample_periph_cs && pack_aux_cs &&
               composite_cs && linear_clamp_sampler && pack_cb && composite_cb;
    }
};

// Creates D3D11 compute shaders, sampler, and constant buffers from the FXC-compiled cs_5_0 bytecode.
[[nodiscard]] HRESULT create_foveated_d3d11_pipelines(
    ID3D11Device* device,
    FoveatedD3D11Pipelines& out) noexcept;

} // namespace xrfg::foveated
