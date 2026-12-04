#include "foveated_d3d12_shaders.hpp"

#include "foveated_composite_shader.hpp"
#include "foveated_downsample_periphery_shader.hpp"
#include "foveated_pack_aux_shader.hpp"
#include "foveated_pack_center_shader.hpp"
#include "foveated_pack_mv_full_shader.hpp"

#include <array>

namespace xrfg::foveated {
namespace {

D3D12_STATIC_SAMPLER_DESC linear_clamp_sampler() noexcept {
    D3D12_STATIC_SAMPLER_DESC s{};
    s.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    s.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    s.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    s.MipLODBias = 0.0f;
    s.MaxAnisotropy = 1;
    s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    s.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
    s.MinLOD = 0.0f;
    s.MaxLOD = D3D12_FLOAT32_MAX;
    s.ShaderRegister = 0;
    s.RegisterSpace = 0;
    s.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    return s;
}

HRESULT create_root_signature(
    ID3D12Device* device,
    UINT root_constant_dwords,
    UINT srv_count,
    UINT uav_count,
    Microsoft::WRL::ComPtr<ID3D12RootSignature>& out) noexcept {
    D3D12_DESCRIPTOR_RANGE srv_range{};
    srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srv_range.NumDescriptors = srv_count;
    srv_range.BaseShaderRegister = 0;
    srv_range.RegisterSpace = 0;
    srv_range.OffsetInDescriptorsFromTableStart = 0;

    D3D12_DESCRIPTOR_RANGE uav_range{};
    uav_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uav_range.NumDescriptors = uav_count;
    uav_range.BaseShaderRegister = 0;
    uav_range.RegisterSpace = 0;
    uav_range.OffsetInDescriptorsFromTableStart = 0;

    std::array<D3D12_ROOT_PARAMETER, 3> params{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.ShaderRegister = 0;
    params[0].Constants.RegisterSpace = 0;
    params[0].Constants.Num32BitValues = root_constant_dwords;
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 1;
    params[1].DescriptorTable.pDescriptorRanges = &srv_range;
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[2].DescriptorTable.NumDescriptorRanges = 1;
    params[2].DescriptorTable.pDescriptorRanges = &uav_range;
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    const auto sampler = linear_clamp_sampler();
    D3D12_ROOT_SIGNATURE_DESC desc{};
    desc.NumParameters = static_cast<UINT>(params.size());
    desc.pParameters = params.data();
    desc.NumStaticSamplers = 1;
    desc.pStaticSamplers = &sampler;
    desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

    Microsoft::WRL::ComPtr<ID3DBlob> serialized, error;
    HRESULT hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &error);
    if (FAILED(hr)) return hr;
    return device->CreateRootSignature(
        0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&out));
}

HRESULT create_compute_pso(
    ID3D12Device* device,
    ID3D12RootSignature* rs,
    const void* bytecode,
    std::size_t bytecode_size,
    Microsoft::WRL::ComPtr<ID3D12PipelineState>& out) noexcept {
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = rs;
    desc.CS.pShaderBytecode = bytecode;
    desc.CS.BytecodeLength = bytecode_size;
    return device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&out));
}

} // namespace

HRESULT create_foveated_pipelines(
    ID3D12Device* device,
    FoveatedPipelines& out) noexcept {
    out = {};
    if (!device) return E_INVALIDARG;

    HRESULT hr = create_root_signature(device, sizeof(PackConstants) / 4u, 4u, 4u, out.pack_rs);
    if (FAILED(hr)) return hr;

    hr = create_compute_pso(
        device, out.pack_rs.Get(),
        g_xrfg_foveated_pack_center_shader, sizeof(g_xrfg_foveated_pack_center_shader),
        out.pack_center_pso);
    if (FAILED(hr)) return hr;

    hr = create_compute_pso(
        device, out.pack_rs.Get(),
        g_xrfg_foveated_pack_mv_full_shader, sizeof(g_xrfg_foveated_pack_mv_full_shader),
        out.pack_mv_full_pso);
    if (FAILED(hr)) return hr;

    hr = create_compute_pso(
        device, out.pack_rs.Get(),
        g_xrfg_foveated_downsample_periphery_shader, sizeof(g_xrfg_foveated_downsample_periphery_shader),
        out.downsample_periph_pso);
    if (FAILED(hr)) return hr;

    hr = create_compute_pso(
        device, out.pack_rs.Get(),
        g_xrfg_foveated_pack_aux_shader, sizeof(g_xrfg_foveated_pack_aux_shader),
        out.pack_aux_pso);
    if (FAILED(hr)) return hr;

    hr = create_root_signature(device, sizeof(CompositeConstants) / 4u, 2u, 1u, out.composite_rs);
    if (FAILED(hr)) return hr;

    hr = create_compute_pso(
        device, out.composite_rs.Get(),
        g_xrfg_foveated_composite_shader, sizeof(g_xrfg_foveated_composite_shader),
        out.composite_pso);
    if (FAILED(hr)) return hr;

    return S_OK;
}

} // namespace xrfg::foveated
