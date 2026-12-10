#include "foveated_d3d11_shaders.hpp"

#include <d3d11.h>
#include <windows.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace xrfg::foveated;
using namespace xrfg::foveated::common;

namespace {

int g_failures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

bool near_f(float a, float b, float eps = 1e-3f) {
    return std::fabs(a - b) <= eps;
}

ComPtr<ID3D11Texture2D> create_tex(
    ID3D11Device* dev,
    UINT w,
    UINT h,
    DXGI_FORMAT fmt,
    UINT bind_flags,
    const void* init_data = nullptr,
    UINT row_pitch = 0) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = bind_flags;
    D3D11_SUBRESOURCE_DATA sd{};
    sd.pSysMem = init_data;
    sd.SysMemPitch = row_pitch;
    ComPtr<ID3D11Texture2D> tex;
    dev->CreateTexture2D(&d, init_data ? &sd : nullptr, tex.GetAddressOf());
    return tex;
}

template <class T>
std::vector<T> readback(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, UINT w, UINT h, DXGI_FORMAT fmt) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_STAGING;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> stage;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, stage.GetAddressOf()))) return {};
    ctx->CopyResource(stage.Get(), tex);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &m))) return {};
    std::vector<T> out(static_cast<std::size_t>(w) * h);
    for (UINT y = 0; y < h; ++y) {
        std::memcpy(
            out.data() + static_cast<std::size_t>(y) * w,
            static_cast<const std::uint8_t*>(m.pData) + static_cast<std::size_t>(y) * m.RowPitch,
            static_cast<std::size_t>(w) * sizeof(T));
    }
    ctx->Unmap(stage.Get(), 0);
    return out;
}

} // namespace

int main() {
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl{};
    const HRESULT hr = D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
        D3D11_SDK_VERSION, dev.GetAddressOf(), &fl, ctx.GetAddressOf());
    check(SUCCEEDED(hr) && dev && ctx, "D3D11 WARP device created");
    if (!dev || !ctx) return 1;

    FoveatedD3D11Pipelines pipe;
    check(SUCCEEDED(create_foveated_d3d11_pipelines(dev.Get(), pipe)) && pipe.valid(),
        "D3D11 foveated compute pipelines created from cs_5_0 bytecode");
    if (!pipe.valid()) return 1;

    // ---- Test 1: CSPackCenterCrop with subrect + mv_delta ----
    {
        constexpr UINT kSrcW = 32, kSrcH = 32;
        constexpr UINT kCropX = 8, kCropY = 6, kCropW = 16, kCropH = 16;

        std::vector<float> src_color(kSrcW * kSrcH * 4);
        std::vector<float> src_depth(kSrcW * kSrcH);
        std::vector<float> src_mv(kSrcW * kSrcH * 2);
        for (UINT y = 0; y < kSrcH; ++y) {
            for (UINT x = 0; x < kSrcW; ++x) {
                const std::size_t i = static_cast<std::size_t>(y) * kSrcW + x;
                src_color[i * 4 + 0] = static_cast<float>(x) / 32.0f;
                src_color[i * 4 + 1] = static_cast<float>(y) / 32.0f;
                src_color[i * 4 + 2] = 0.25f;
                src_color[i * 4 + 3] = 1.0f;
                src_depth[i] = static_cast<float>(x + y) / 64.0f;
                src_mv[i * 2 + 0] = 1.5f;
                src_mv[i * 2 + 1] = -2.25f;
            }
        }

        auto c_in = create_tex(dev.Get(), kSrcW, kSrcH, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D11_BIND_SHADER_RESOURCE, src_color.data(), kSrcW * 16);
        auto d_in = create_tex(dev.Get(), kSrcW, kSrcH, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_SHADER_RESOURCE, src_depth.data(), kSrcW * 4);
        auto m_in = create_tex(dev.Get(), kSrcW, kSrcH, DXGI_FORMAT_R32G32_FLOAT, D3D11_BIND_SHADER_RESOURCE, src_mv.data(), kSrcW * 8);

        auto c_out = create_tex(dev.Get(), kCropW, kCropH, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D11_BIND_UNORDERED_ACCESS);
        auto d_out = create_tex(dev.Get(), kCropW, kCropH, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_UNORDERED_ACCESS);
        auto m_out = create_tex(dev.Get(), kCropW, kCropH, DXGI_FORMAT_R32G32_FLOAT, D3D11_BIND_UNORDERED_ACCESS);

        ComPtr<ID3D11ShaderResourceView> csrv, dsrv, msrv;
        ComPtr<ID3D11UnorderedAccessView> cuav, duav, muav;
        dev->CreateShaderResourceView(c_in.Get(), nullptr, csrv.GetAddressOf());
        dev->CreateShaderResourceView(d_in.Get(), nullptr, dsrv.GetAddressOf());
        dev->CreateShaderResourceView(m_in.Get(), nullptr, msrv.GetAddressOf());
        dev->CreateUnorderedAccessView(c_out.Get(), nullptr, cuav.GetAddressOf());
        dev->CreateUnorderedAccessView(d_out.Get(), nullptr, duav.GetAddressOf());
        dev->CreateUnorderedAccessView(m_out.Get(), nullptr, muav.GetAddressOf());

        PackConstants pc{};
        pc.dst_size[0] = kCropW; pc.dst_size[1] = kCropH;
        pc.src_color_origin[0] = kCropX; pc.src_color_origin[1] = kCropY;
        pc.src_depth_origin[0] = kCropX; pc.src_depth_origin[1] = kCropY;
        pc.src_mv_origin[0] = kCropX; pc.src_mv_origin[1] = kCropY;
        pc.src_color_max[0] = kSrcW - 1; pc.src_color_max[1] = kSrcH - 1;
        pc.src_depth_max[0] = kSrcW - 1; pc.src_depth_max[1] = kSrcH - 1;
        pc.src_mv_max[0] = kSrcW - 1; pc.src_mv_max[1] = kSrcH - 1;
        pc.mv_delta[0] = 3.0f;
        pc.mv_delta[1] = -4.0f;

        D3D11_MAPPED_SUBRESOURCE mp{};
        check(SUCCEEDED(ctx->Map(pipe.pack_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mp)), "Map pack CB");
        std::memcpy(mp.pData, &pc, sizeof(pc));
        ctx->Unmap(pipe.pack_cb.Get(), 0);

        ID3D11Buffer* cb = pipe.pack_cb.Get();
        ID3D11ShaderResourceView* srvs[4]{csrv.Get(), dsrv.Get(), msrv.Get(), nullptr};
        ID3D11UnorderedAccessView* uavs[4]{cuav.Get(), duav.Get(), muav.Get(), nullptr};
        ctx->CSSetShader(pipe.pack_center_cs.Get(), nullptr, 0);
        ctx->CSSetConstantBuffers(0, 1, &cb);
        ctx->CSSetShaderResources(0, 4, srvs);
        ctx->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
        ctx->Dispatch((kCropW + 7) / 8, (kCropH + 7) / 8, 1);

        ID3D11UnorderedAccessView* null_uavs[4]{};
        ctx->CSSetUnorderedAccessViews(0, 4, null_uavs, nullptr);

        struct F4 { float r, g, b, a; };
        struct F2 { float x, y; };
        auto rc = readback<F4>(dev.Get(), ctx.Get(), c_out.Get(), kCropW, kCropH, DXGI_FORMAT_R32G32B32A32_FLOAT);
        auto rd = readback<float>(dev.Get(), ctx.Get(), d_out.Get(), kCropW, kCropH, DXGI_FORMAT_R32_FLOAT);
        auto rm = readback<F2>(dev.Get(), ctx.Get(), m_out.Get(), kCropW, kCropH, DXGI_FORMAT_R32G32_FLOAT);

        check(rc.size() == kCropW * kCropH && near_f(rc[0].r, 8.0f / 32.0f) && near_f(rc[0].g, 6.0f / 32.0f),
            "D3D11 CSPackCenterCrop origin color matches exact crop");
        check(rd.size() == kCropW * kCropH && near_f(rd[0], 14.0f / 64.0f),
            "D3D11 CSPackCenterCrop origin depth matches exact crop");
        check(rm.size() == kCropW * kCropH && near_f(rm[0].x, 4.5f) && near_f(rm[0].y, -6.25f),
            "D3D11 CSPackCenterCrop applies mv_delta accurately");
    }

    // ---- Test 2: CSCompositeFoveated feathered blend ----
    {
        constexpr UINT kW = 32, kH = 32;
        std::vector<float> periph_data(kW * kH * 4);
        std::vector<float> center_data(16 * 16 * 4);
        for (UINT i = 0; i < kW * kH; ++i) {
            periph_data[i * 4 + 0] = 0.0f;
            periph_data[i * 4 + 1] = 0.0f;
            periph_data[i * 4 + 2] = 1.0f;
            periph_data[i * 4 + 3] = 1.0f;
        }
        for (UINT i = 0; i < 16 * 16; ++i) {
            center_data[i * 4 + 0] = 1.0f;
            center_data[i * 4 + 1] = 0.0f;
            center_data[i * 4 + 2] = 0.0f;
            center_data[i * 4 + 3] = 1.0f;
        }

        auto p_tex = create_tex(dev.Get(), kW, kH, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D11_BIND_SHADER_RESOURCE, periph_data.data(), kW * 16);
        auto c_tex = create_tex(dev.Get(), 16, 16, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D11_BIND_SHADER_RESOURCE, center_data.data(), 16 * 16);
        auto o_tex = create_tex(dev.Get(), kW, kH, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D11_BIND_UNORDERED_ACCESS);

        ComPtr<ID3D11ShaderResourceView> psrv, csrv;
        ComPtr<ID3D11UnorderedAccessView> ouav;
        dev->CreateShaderResourceView(p_tex.Get(), nullptr, psrv.GetAddressOf());
        dev->CreateShaderResourceView(c_tex.Get(), nullptr, csrv.GetAddressOf());
        dev->CreateUnorderedAccessView(o_tex.Get(), nullptr, ouav.GetAddressOf());

        CompositeConstants cc{};
        cc.eye_out_origin[0] = 0; cc.eye_out_origin[1] = 0;
        cc.eye_out_size[0] = kW; cc.eye_out_size[1] = kH;
        cc.periph_uv_origin[0] = 0.0f; cc.periph_uv_origin[1] = 0.0f;
        cc.periph_uv_extent[0] = 1.0f; cc.periph_uv_extent[1] = 1.0f;
        cc.periph_uv_min[0] = 0.5f / kW; cc.periph_uv_min[1] = 0.5f / kH;
        cc.periph_uv_max[0] = 1.0f - cc.periph_uv_min[0]; cc.periph_uv_max[1] = 1.0f - cc.periph_uv_min[1];
        cc.eval_uv_origin[0] = 0.25f; cc.eval_uv_origin[1] = 0.25f;
        cc.eval_uv_inv_size[0] = 2.0f; cc.eval_uv_inv_size[1] = 2.0f;
        cc.disp_bounds[0] = 0.25f; cc.disp_bounds[1] = 0.25f;
        cc.disp_bounds[2] = 0.75f; cc.disp_bounds[3] = 0.75f;
        cc.feather_uv[0] = 0.05f; cc.feather_uv[1] = 0.05f;

        D3D11_MAPPED_SUBRESOURCE mp{};
        check(SUCCEEDED(ctx->Map(pipe.composite_cb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mp)), "Map composite CB");
        std::memcpy(mp.pData, &cc, sizeof(cc));
        ctx->Unmap(pipe.composite_cb.Get(), 0);

        ID3D11Buffer* cb = pipe.composite_cb.Get();
        ID3D11SamplerState* samp = pipe.linear_clamp_sampler.Get();
        ID3D11ShaderResourceView* srvs[2]{psrv.Get(), csrv.Get()};
        ID3D11UnorderedAccessView* uav = ouav.Get();
        ctx->CSSetShader(pipe.composite_cs.Get(), nullptr, 0);
        ctx->CSSetConstantBuffers(0, 1, &cb);
        ctx->CSSetSamplers(0, 1, &samp);
        ctx->CSSetShaderResources(0, 2, srvs);
        ctx->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
        ctx->Dispatch((kW + 7) / 8, (kH + 7) / 8, 1);

        ID3D11UnorderedAccessView* null_uav = nullptr;
        ctx->CSSetUnorderedAccessViews(0, 1, &null_uav, nullptr);

        struct F4 { float r, g, b, a; };
        auto ro = readback<F4>(dev.Get(), ctx.Get(), o_tex.Get(), kW, kH, DXGI_FORMAT_R32G32B32A32_FLOAT);
        check(ro.size() == kW * kH, "D3D11 composite readback size");
        // Corner (0,0) must be pure periphery (blue)
        check(near_f(ro[0].r, 0.0f) && near_f(ro[0].b, 1.0f), "D3D11 composite corner is periphery");
        // Center (16,16) must be pure center (red)
        const auto& mid = ro[16 * kW + 16];
        check(near_f(mid.r, 1.0f) && near_f(mid.b, 0.0f), "D3D11 composite middle is center");
    }

    if (g_failures == 0) {
        std::printf("PASS: xrfg_foveated_d3d11_gpu_tests\n");
        return 0;
    }
    return 1;
}
