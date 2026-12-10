#include "foveated_d3d12_shaders.hpp"
#include "xrfg/foveated_math.hpp"

#include <d3d12.h>
#include <dxgi1_4.h>
#include <windows.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;

int failures = 0;
void expect(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++failures;
    }
}

UINT align256(UINT v) { return (v + 255u) & ~255u; }

ComPtr<ID3D12Resource> create_tex2d(
    ID3D12Device* dev, UINT w, UINT h, DXGI_FORMAT fmt,
    D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES init_state) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    d.Width = w;
    d.Height = h;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = fmt;
    d.SampleDesc.Count = 1;
    d.Flags = flags;
    ComPtr<ID3D12Resource> res;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, init_state, nullptr, IID_PPV_ARGS(&res)))) {
        return nullptr;
    }
    return res;
}

ComPtr<ID3D12Resource> create_buf(ID3D12Device* dev, UINT64 size, D3D12_HEAP_TYPE type, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp{};
    hp.Type = type;
    D3D12_RESOURCE_DESC d{};
    d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    d.Width = size;
    d.Height = 1;
    d.DepthOrArraySize = 1;
    d.MipLevels = 1;
    d.Format = DXGI_FORMAT_UNKNOWN;
    d.SampleDesc.Count = 1;
    d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> res;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&res)))) {
        return nullptr;
    }
    return res;
}

void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = before;
    b.Transition.StateAfter = after;
    list->ResourceBarrier(1, &b);
}

void make_srv(ID3D12Device* dev, ID3D12Resource* res, DXGI_FORMAT fmt, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = fmt;
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Texture2D.MipLevels = 1;
    dev->CreateShaderResourceView(res, &d, h);
}

void make_uav(ID3D12Device* dev, ID3D12Resource* res, DXGI_FORMAT fmt, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
    d.Format = fmt;
    d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    dev->CreateUnorderedAccessView(res, nullptr, &d, h);
}

} // namespace

int main() {
    ComPtr<IDXGIFactory4> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
        std::fprintf(stderr, "CreateDXGIFactory1 failed\n");
        return EXIT_FAILURE;
    }
    ComPtr<IDXGIAdapter> warp;
    if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)))) {
        std::fprintf(stderr, "EnumWarpAdapter failed\n");
        return EXIT_FAILURE;
    }
    ComPtr<ID3D12Device> dev;
    if (FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev)))) {
        std::fprintf(stderr, "D3D12CreateDevice(WARP) failed\n");
        return EXIT_FAILURE;
    }

    xrfg::foveated::FoveatedPipelines pipes;
    expect(SUCCEEDED(xrfg::foveated::create_foveated_pipelines(dev.Get(), pipes)) && pipes.valid(),
        "create_foveated_pipelines on WARP");

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    expect(SUCCEEDED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue))), "CreateCommandQueue");
    expect(SUCCEEDED(dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc))), "CreateCommandAllocator");
    expect(SUCCEEDED(dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list))), "CreateCommandList");
    expect(SUCCEEDED(dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))), "CreateFence");

    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.NumDescriptors = 32;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    ComPtr<ID3D12DescriptorHeap> heap;
    expect(SUCCEEDED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap))), "CreateDescriptorHeap");
    const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto cpu = [&](UINT i) {
        auto h = heap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += SIZE_T(i) * inc;
        return h;
    };
    auto gpu = [&](UINT i) {
        auto h = heap->GetGPUDescriptorHandleForHeapStart();
        h.ptr += UINT64(i) * inc;
        return h;
    };

    // Test 1: Pack a 64x64 center crop from a 128x128 RGBA32F color + R32F depth + RG32F MV buffer,
    // then composite a green center onto a red periphery into a 128x128 RGBA32F output.
    constexpr UINT W = 128, H = 128, CW = 64, CH = 64, CX = 32, CY = 32;

    auto src_color = create_tex2d(dev.Get(), W, H, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    auto src_depth = create_tex2d(dev.Get(), W, H, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    auto src_mv = create_tex2d(dev.Get(), W, H, DXGI_FORMAT_R32G32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);

    auto dst_color = create_tex2d(dev.Get(), CW, CH, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto dst_depth = create_tex2d(dev.Get(), CW, CH, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    auto dst_mv = create_tex2d(dev.Get(), CW, CH, DXGI_FORMAT_R32G32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    auto periph_tex = create_tex2d(dev.Get(), W, H, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    auto center_tex = create_tex2d(dev.Get(), CW, CH, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    auto comp_out = create_tex2d(dev.Get(), W, H, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

    const UINT c_pitch = align256(W * 16);
    const UINT d_pitch = align256(W * 4);
    const UINT m_pitch = align256(W * 8);
    const UINT cc_pitch = align256(CW * 16);

    auto up_c = create_buf(dev.Get(), UINT64(c_pitch) * H, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto up_d = create_buf(dev.Get(), UINT64(d_pitch) * H, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto up_m = create_buf(dev.Get(), UINT64(m_pitch) * H, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto up_p = create_buf(dev.Get(), UINT64(c_pitch) * H, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
    auto up_ct = create_buf(dev.Get(), UINT64(cc_pitch) * CH, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);

    auto rb_pack_c = create_buf(dev.Get(), UINT64(cc_pitch) * CH, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);
    auto rb_comp = create_buf(dev.Get(), UINT64(c_pitch) * H, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST);

    {
        unsigned char* p = nullptr;
        up_c->Map(0, nullptr, reinterpret_cast<void**>(&p));
        for (UINT y = 0; y < H; ++y) {
            auto* row = reinterpret_cast<float*>(p + y * c_pitch);
            for (UINT x = 0; x < W; ++x) {
                row[x * 4 + 0] = float(x);
                row[x * 4 + 1] = float(y);
                row[x * 4 + 2] = 0.5f;
                row[x * 4 + 3] = 1.0f;
            }
        }
        up_c->Unmap(0, nullptr);

        up_d->Map(0, nullptr, reinterpret_cast<void**>(&p));
        for (UINT y = 0; y < H; ++y) {
            auto* row = reinterpret_cast<float*>(p + y * d_pitch);
            for (UINT x = 0; x < W; ++x) row[x] = 0.25f;
        }
        up_d->Unmap(0, nullptr);

        up_m->Map(0, nullptr, reinterpret_cast<void**>(&p));
        for (UINT y = 0; y < H; ++y) {
            auto* row = reinterpret_cast<float*>(p + y * m_pitch);
            for (UINT x = 0; x < W; ++x) { row[x * 2 + 0] = 1.0f; row[x * 2 + 1] = -2.0f; }
        }
        up_m->Unmap(0, nullptr);

        // Periphery = pure red (1, 0, 0, 1); Center = pure green (0, 1, 0, 1)
        up_p->Map(0, nullptr, reinterpret_cast<void**>(&p));
        for (UINT y = 0; y < H; ++y) {
            auto* row = reinterpret_cast<float*>(p + y * c_pitch);
            for (UINT x = 0; x < W; ++x) { row[x * 4 + 0] = 1.0f; row[x * 4 + 1] = 0.0f; row[x * 4 + 2] = 0.0f; row[x * 4 + 3] = 1.0f; }
        }
        up_p->Unmap(0, nullptr);

        up_ct->Map(0, nullptr, reinterpret_cast<void**>(&p));
        for (UINT y = 0; y < CH; ++y) {
            auto* row = reinterpret_cast<float*>(p + y * cc_pitch);
            for (UINT x = 0; x < CW; ++x) { row[x * 4 + 0] = 0.0f; row[x * 4 + 1] = 1.0f; row[x * 4 + 2] = 0.0f; row[x * 4 + 3] = 1.0f; }
        }
        up_ct->Unmap(0, nullptr);
    }

    auto upload_tex = [&](ID3D12Resource* dst, ID3D12Resource* src, UINT w, UINT h, DXGI_FORMAT fmt, UINT pitch) {
        D3D12_TEXTURE_COPY_LOCATION dloc{};
        dloc.pResource = dst;
        dloc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION sloc{};
        sloc.pResource = src;
        sloc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        sloc.PlacedFootprint.Footprint = {fmt, w, h, 1, pitch};
        list->CopyTextureRegion(&dloc, 0, 0, 0, &sloc, nullptr);
    };
    upload_tex(src_color.Get(), up_c.Get(), W, H, DXGI_FORMAT_R32G32B32A32_FLOAT, c_pitch);
    upload_tex(src_depth.Get(), up_d.Get(), W, H, DXGI_FORMAT_R32_FLOAT, d_pitch);
    upload_tex(src_mv.Get(), up_m.Get(), W, H, DXGI_FORMAT_R32G32_FLOAT, m_pitch);
    upload_tex(periph_tex.Get(), up_p.Get(), W, H, DXGI_FORMAT_R32G32B32A32_FLOAT, c_pitch);
    upload_tex(center_tex.Get(), up_ct.Get(), CW, CH, DXGI_FORMAT_R32G32B32A32_FLOAT, cc_pitch);

    transition(list.Get(), src_color.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(list.Get(), src_depth.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(list.Get(), src_mv.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(list.Get(), periph_tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(list.Get(), center_tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

    ID3D12DescriptorHeap* heaps[] = {heap.Get()};
    list->SetDescriptorHeaps(1, heaps);

    // Run CSPackCenterCrop
    make_srv(dev.Get(), src_color.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT, cpu(0));
    make_srv(dev.Get(), src_depth.Get(), DXGI_FORMAT_R32_FLOAT, cpu(1));
    make_srv(dev.Get(), src_mv.Get(), DXGI_FORMAT_R32G32_FLOAT, cpu(2));
    make_srv(dev.Get(), nullptr, DXGI_FORMAT_R8_UNORM, cpu(3));
    make_uav(dev.Get(), dst_color.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT, cpu(4));
    make_uav(dev.Get(), dst_depth.Get(), DXGI_FORMAT_R32_FLOAT, cpu(5));
    make_uav(dev.Get(), dst_mv.Get(), DXGI_FORMAT_R32G32_FLOAT, cpu(6));
    make_uav(dev.Get(), nullptr, DXGI_FORMAT_R8_UNORM, cpu(7));

    xrfg::foveated::PackConstants pc{};
    pc.dst_size[0] = CW; pc.dst_size[1] = CH;
    pc.src_color_origin[0] = CX; pc.src_color_origin[1] = CY;
    pc.src_depth_origin[0] = CX; pc.src_depth_origin[1] = CY;
    pc.src_mv_origin[0] = CX; pc.src_mv_origin[1] = CY;
    pc.src_color_max[0] = W - 1; pc.src_color_max[1] = H - 1;
    pc.src_depth_max[0] = W - 1; pc.src_depth_max[1] = H - 1;
    pc.src_mv_max[0] = W - 1; pc.src_mv_max[1] = H - 1;

    list->SetComputeRootSignature(pipes.pack_rs.Get());
    list->SetPipelineState(pipes.pack_center_pso.Get());
    list->SetComputeRoot32BitConstants(0, sizeof(pc) / 4u, &pc, 0);
    list->SetComputeRootDescriptorTable(1, gpu(0));
    list->SetComputeRootDescriptorTable(2, gpu(4));
    list->Dispatch(CW / 8u, CH / 8u, 1u);

    // Run CSCompositeFoveated (center box [0.25..0.75], feather 0.08, no debug box)
    make_srv(dev.Get(), periph_tex.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT, cpu(16));
    make_srv(dev.Get(), center_tex.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT, cpu(17));
    make_uav(dev.Get(), comp_out.Get(), DXGI_FORMAT_R32G32B32A32_FLOAT, cpu(18));

    xrfg::foveated::CompositeConstants cc{};
    cc.eye_out_origin[0] = 0; cc.eye_out_origin[1] = 0;
    cc.eye_out_size[0] = W; cc.eye_out_size[1] = H;
    cc.periph_uv_origin[0] = 0.0f; cc.periph_uv_origin[1] = 0.0f;
    cc.periph_uv_extent[0] = 1.0f; cc.periph_uv_extent[1] = 1.0f;
    cc.periph_uv_min[0] = 0.5f / W; cc.periph_uv_min[1] = 0.5f / H;
    cc.periph_uv_max[0] = 1.0f - 0.5f / W; cc.periph_uv_max[1] = 1.0f - 0.5f / H;
    cc.eval_uv_origin[0] = 0.25f; cc.eval_uv_origin[1] = 0.25f;
    cc.eval_uv_inv_size[0] = 2.0f; cc.eval_uv_inv_size[1] = 2.0f;
    cc.disp_bounds[0] = 0.25f; cc.disp_bounds[1] = 0.25f;
    cc.disp_bounds[2] = 0.75f; cc.disp_bounds[3] = 0.75f;
    cc.feather_uv[0] = 0.08f; cc.feather_uv[1] = 0.08f;
    cc.debug_box = 0u;
    cc.elliptical_mask = 1u;

    list->SetComputeRootSignature(pipes.composite_rs.Get());
    list->SetPipelineState(pipes.composite_pso.Get());
    list->SetComputeRoot32BitConstants(0, sizeof(cc) / 4u, &cc, 0);
    list->SetComputeRootDescriptorTable(1, gpu(16));
    list->SetComputeRootDescriptorTable(2, gpu(18));
    list->Dispatch(W / 8u, H / 8u, 1u);

    transition(list.Get(), dst_color.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(list.Get(), comp_out.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);

    auto readback_tex = [&](ID3D12Resource* src, ID3D12Resource* dst, UINT w, UINT h, DXGI_FORMAT fmt, UINT pitch) {
        D3D12_TEXTURE_COPY_LOCATION dloc{};
        dloc.pResource = dst;
        dloc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dloc.PlacedFootprint.Footprint = {fmt, w, h, 1, pitch};
        D3D12_TEXTURE_COPY_LOCATION sloc{};
        sloc.pResource = src;
        sloc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        list->CopyTextureRegion(&dloc, 0, 0, 0, &sloc, nullptr);
    };
    readback_tex(dst_color.Get(), rb_pack_c.Get(), CW, CH, DXGI_FORMAT_R32G32B32A32_FLOAT, cc_pitch);
    readback_tex(comp_out.Get(), rb_comp.Get(), W, H, DXGI_FORMAT_R32G32B32A32_FLOAT, c_pitch);

    expect(SUCCEEDED(list->Close()), "Close command list");
    ID3D12CommandList* lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
    HANDLE ev = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    expect(SUCCEEDED(queue->Signal(fence.Get(), 1)), "Signal fence");
    expect(SUCCEEDED(fence->SetEventOnCompletion(1, ev)), "SetEventOnCompletion");
    WaitForSingleObject(ev, 5000);
    CloseHandle(ev);

    // Verify packed crop values match exact source coordinates (CX + x, CY + y).
    {
        unsigned char* p = nullptr;
        expect(SUCCEEDED(rb_pack_c->Map(0, nullptr, reinterpret_cast<void**>(&p))), "Map pack readback");
        bool exact = true;
        for (UINT y = 0; y < CH && exact; ++y) {
            const auto* row = reinterpret_cast<const float*>(p + y * cc_pitch);
            for (UINT x = 0; x < CW; ++x) {
                if (std::fabs(row[x * 4 + 0] - float(CX + x)) > 1e-4f ||
                    std::fabs(row[x * 4 + 1] - float(CY + y)) > 1e-4f) {
                    exact = false;
                    break;
                }
            }
        }
        rb_pack_c->Unmap(0, nullptr);
        expect(exact, "CSPackCenterCrop copies exact 1:1 crop texels");
    }

    // Verify composite output: corner = pure red (periphery), middle = pure green (center), border = blended.
    {
        unsigned char* p = nullptr;
        expect(SUCCEEDED(rb_comp->Map(0, nullptr, reinterpret_cast<void**>(&p))), "Map composite readback");
        auto px = [&](UINT x, UINT y) {
            return reinterpret_cast<const float*>(p + y * c_pitch) + x * 4;
        };
        const float* corner = px(4, 4);
        const float* box_corner = px(36, 36); // inside rect [0.25..0.75] but outside inscribed ellipse (e_dist=1.21)
        const float* center = px(64, 64);
        const float* edge = px(36, 64); // u = 36.5/128 = 0.285 (inside ellipse feather band)
        expect(corner[0] > 0.99f && corner[1] < 0.01f, "composite corner is pure periphery");
        expect(box_corner[0] > 0.99f && box_corner[1] < 0.01f, "elliptical mask clips rectangular box corners to pure periphery");
        expect(center[1] > 0.99f && center[0] < 0.01f, "composite middle is pure center");
        expect(edge[0] > 0.10f && edge[0] < 0.90f && edge[1] > 0.10f && edge[1] < 0.90f,
            "composite feather band smoothly blends periphery and center");
        rb_comp->Unmap(0, nullptr);
    }

    if (failures > 0) {
        std::fprintf(stderr, "foveated_d3d12_gpu_tests: %d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    std::printf("foveated_d3d12_gpu_tests: all passed\n");
    return EXIT_SUCCESS;
}
