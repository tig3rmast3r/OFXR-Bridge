#include "foveated_d3d11_shaders.hpp"

#include "foveated_composite_shader.hpp"
#include "foveated_downsample_periphery_shader.hpp"
#include "foveated_pack_aux_shader.hpp"
#include "foveated_pack_center_shader.hpp"
#include "foveated_pack_mv_full_shader.hpp"

namespace xrfg::foveated {

HRESULT create_foveated_d3d11_pipelines(
    ID3D11Device* device,
    FoveatedD3D11Pipelines& out) noexcept {
    if (!device) return E_INVALIDARG;
    out = {};

    HRESULT hr = device->CreateComputeShader(
        g_xrfg_foveated_pack_center_shader,
        sizeof(g_xrfg_foveated_pack_center_shader),
        nullptr,
        out.pack_center_cs.GetAddressOf());
    if (FAILED(hr)) return hr;

    hr = device->CreateComputeShader(
        g_xrfg_foveated_pack_mv_full_shader,
        sizeof(g_xrfg_foveated_pack_mv_full_shader),
        nullptr,
        out.pack_mv_full_cs.GetAddressOf());
    if (FAILED(hr)) return hr;

    hr = device->CreateComputeShader(
        g_xrfg_foveated_downsample_periphery_shader,
        sizeof(g_xrfg_foveated_downsample_periphery_shader),
        nullptr,
        out.downsample_periph_cs.GetAddressOf());
    if (FAILED(hr)) return hr;

    hr = device->CreateComputeShader(
        g_xrfg_foveated_pack_aux_shader,
        sizeof(g_xrfg_foveated_pack_aux_shader),
        nullptr,
        out.pack_aux_cs.GetAddressOf());
    if (FAILED(hr)) return hr;

    hr = device->CreateComputeShader(
        g_xrfg_foveated_composite_shader,
        sizeof(g_xrfg_foveated_composite_shader),
        nullptr,
        out.composite_cs.GetAddressOf());
    if (FAILED(hr)) return hr;

    D3D11_SAMPLER_DESC samp{};
    samp.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    samp.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    samp.MaxLOD = D3D11_FLOAT32_MAX;
    hr = device->CreateSamplerState(&samp, out.linear_clamp_sampler.GetAddressOf());
    if (FAILED(hr)) return hr;

    // D3D11 constant buffer sizes must be multiples of 16 bytes.
    static constexpr UINT kPackCbBytes =
        static_cast<UINT>((sizeof(common::PackConstants) + 15u) & ~std::size_t{15u});
    static constexpr UINT kCompositeCbBytes =
        static_cast<UINT>((sizeof(common::CompositeConstants) + 15u) & ~std::size_t{15u});

    D3D11_BUFFER_DESC cb{};
    cb.Usage = D3D11_USAGE_DYNAMIC;
    cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    cb.ByteWidth = kPackCbBytes;
    hr = device->CreateBuffer(&cb, nullptr, out.pack_cb.GetAddressOf());
    if (FAILED(hr)) return hr;

    cb.ByteWidth = kCompositeCbBytes;
    hr = device->CreateBuffer(&cb, nullptr, out.composite_cb.GetAddressOf());
    if (FAILED(hr)) return hr;

    return S_OK;
}

} // namespace xrfg::foveated
