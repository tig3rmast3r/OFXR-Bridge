#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "cursor_fix_blobs_shader.hpp"
#include "cursor_fix_detect_shader.hpp"
#include "cursor_fix_match_shader.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT kGridSize = 256U;
constexpr UINT kMaxRawBlobs = 128U;
constexpr UINT kBlobsBytes = 16U + kMaxRawBlobs * 16U;
constexpr UINT kMaxViews = 2U;
constexpr UINT kTrackStride = 64U;
constexpr UINT kSrvCount = 8U;
constexpr UINT kUavCount = 3U;

constexpr UINT kFlagHasGameMotion = 2U;
constexpr UINT kFlagHasMouseDelta = 4U;

struct CursorFixConstants {
    UINT width{};
    UINT height{};
    UINT slice{};
    UINT eye_slot{};
    std::array<float, 4> target_rect{};
    std::array<float, 4> source_rect{};
    std::array<float, 4> target_tangents{};
    std::array<float, 4> source_tangents{};
    std::array<float, 4> target_to_source_rotation{0.0F, 0.0F, 0.0F, 1.0F};
    std::array<float, 4> synthetic_to_current_rotation{0.0F, 0.0F, 0.0F, 1.0F};
    std::array<float, 4> game_motion_rect{};
    std::array<float, 4> motion_output_rect{};
    std::array<float, 2> game_motion_scale{};
    std::array<float, 2> game_motion_jitter_delta{};
    std::array<float, 2> mouse_delta{};
    float fraction{0.5F};
    UINT flags{};
    float sensitivity{0.5F};
    float max_size_fraction{0.03F};
    float tolerance{0.5F};
    UINT debug_flags{};
    std::array<float, 2> prev_cursor_pos{};
    float prev_cursor_weight{};
    float stereo_hint_y{-1.0F};
};
static_assert(sizeof(CursorFixConstants) == 52U * sizeof(UINT));

struct CursorTrackCpu {
    std::uint32_t valid{};
    std::uint32_t mode{};
    std::uint32_t blob_count{};
    std::uint32_t diag_packed{};
    float posA_B[2]{};
    float posA_camB[2]{};
    float posB[2]{};
    float posB_camB[2]{};
    float half_extent[2]{};
    float confidence{};
    float pad0{};
};
static_assert(sizeof(CursorTrackCpu) == kTrackStride);

int g_failures = 0;

void expect(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++g_failures;
    }
}

UINT align256(UINT v) { return (v + 255U) & ~255U; }

std::array<float, 4> symmetric_tangents(float fov_x_deg, float fov_y_deg) {
    constexpr float kDegToRad = 3.14159265358979323846F / 180.0F;
    const float tx = std::tan(fov_x_deg * 0.5F * kDegToRad);
    const float ty = std::tan(fov_y_deg * 0.5F * kDegToRad);
    return {-tx, tx, ty, -ty};
}

struct ImageRGBA8 {
    UINT width{};
    UINT height{};
    std::vector<std::uint8_t> pixels;

    ImageRGBA8(UINT w, UINT h, std::uint8_t r, std::uint8_t g, std::uint8_t b)
        : width(w), height(h), pixels(static_cast<std::size_t>(w) * h * 4U) {
        for (std::size_t i = 0; i < static_cast<std::size_t>(w) * h; ++i) {
            pixels[i * 4U + 0U] = r;
            pixels[i * 4U + 1U] = g;
            pixels[i * 4U + 2U] = b;
            pixels[i * 4U + 3U] = 255U;
        }
    }

    void set_pixel(int x, int y, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        if (x < 0 || y < 0 || x >= static_cast<int>(width) || y >= static_cast<int>(height)) {
            return;
        }
        const std::size_t idx = (static_cast<std::size_t>(y) * width + static_cast<std::size_t>(x)) * 4U;
        pixels[idx + 0U] = r;
        pixels[idx + 1U] = g;
        pixels[idx + 2U] = b;
        pixels[idx + 3U] = 255U;
    }

    // Draw a hollow ring cursor (models MSFS VR hover/far ring cursor).
    void draw_cursor_ring(float cx, float cy, float r_outer, float r_inner) {
        const int x0 = std::max(0, static_cast<int>(std::floor(cx - r_outer - 2.0F)));
        const int x1 = std::min(static_cast<int>(width) - 1, static_cast<int>(std::ceil(cx + r_outer + 2.0F)));
        const int y0 = std::max(0, static_cast<int>(std::floor(cy - r_outer - 2.0F)));
        const int y1 = std::min(static_cast<int>(height) - 1, static_cast<int>(std::ceil(cy + r_outer + 2.0F)));
        for (int y = y0; y <= y1; ++y) {
            for (int x = x0; x <= x1; ++x) {
                const float d = std::hypot(static_cast<float>(x) - cx, static_cast<float>(y) - cy);
                if (d >= r_inner && d <= r_outer) {
                    set_pixel(x, y, 240, 244, 248);
                }
            }
        }
    }

    // Draw a crisp compact VR disc/arrow cursor with dark border + bright core.
    void draw_cursor_disc(float cx, float cy, float rx, float ry) {
        const int x0 = std::max(0, static_cast<int>(std::floor(cx - rx - 2.0F)));
        const int x1 = std::min(static_cast<int>(width) - 1, static_cast<int>(std::ceil(cx + rx + 2.0F)));
        const int y0 = std::max(0, static_cast<int>(std::floor(cy - ry - 2.0F)));
        const int y1 = std::min(static_cast<int>(height) - 1, static_cast<int>(std::ceil(cy + ry + 2.0F)));
        for (int y = y0; y <= y1; ++y) {
            for (int x = x0; x <= x1; ++x) {
                const float nx = (static_cast<float>(x) - cx) / std::max(rx, 1.0F);
                const float ny = (static_cast<float>(y) - cy) / std::max(ry, 1.0F);
                const float r2 = nx * nx + ny * ny;
                if (r2 <= 0.72F) {
                    set_pixel(x, y, 245, 248, 252);
                } else if (r2 <= 1.0F) {
                    set_pixel(x, y, 30, 34, 40);
                }
            }
        }
    }

    // Draw a thin high-res arrow/crosshair cursor (tests that bounded r_jit does not erase thin features).
    void draw_thin_cross_cursor(float cx, float cy, float arm_x, float arm_y, float half_thick) {
        const int x0 = std::max(0, static_cast<int>(std::floor(cx - arm_x - 2.0F)));
        const int x1 = std::min(static_cast<int>(width) - 1, static_cast<int>(std::ceil(cx + arm_x + 2.0F)));
        const int y0 = std::max(0, static_cast<int>(std::floor(cy - arm_y - 2.0F)));
        const int y1 = std::min(static_cast<int>(height) - 1, static_cast<int>(std::ceil(cy + arm_y + 2.0F)));
        for (int y = y0; y <= y1; ++y) {
            for (int x = x0; x <= x1; ++x) {
                const float dx = std::fabs(static_cast<float>(x) - cx);
                const float dy = std::fabs(static_cast<float>(y) - cy);
                if ((dx <= half_thick && dy <= arm_y) || (dy <= half_thick && dx <= arm_x)) {
                    set_pixel(x, y, 248, 250, 255);
                }
            }
        }
    }

    // Draw a long 1D cockpit window strut / frame bar along a line ax + by + c = 0.
    void draw_1d_bar(float nx, float ny, float offset, float half_width,
                     std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        for (UINT y = 0; y < height; ++y) {
            for (UINT x = 0; x < width; ++x) {
                const float dist = std::fabs(nx * static_cast<float>(x) + ny * static_cast<float>(y) - offset);
                if (dist <= half_width) {
                    set_pixel(static_cast<int>(x), static_cast<int>(y), r, g, b);
                }
            }
        }
    }

    // Draw a long 1D cockpit window strut with a sunlit contrast peak near (peak_x, peak_y)
    // so CursorBlobsCS places candidate blobs right in the center of the eye, stressing
    // CursorMatchCS's final bbox outer-ring rejection (v1338 / v1365 failure mode).
    void draw_1d_bar_peaked(float nx, float ny, float offset, float half_width,
                            float peak_x, float peak_y) {
        for (UINT y = 0; y < height; ++y) {
            for (UINT x = 0; x < width; ++x) {
                const float fx = static_cast<float>(x);
                const float fy = static_cast<float>(y);
                const float dist = std::fabs(nx * fx + ny * fy - offset);
                if (dist <= half_width) {
                    const float along = std::hypot(fx - peak_x, fy - peak_y);
                    // Darkest (highest contrast against bright sky) near center, slightly lighter far away,
                    // while staying high-contrast along the entire bar.
                    const float t = std::clamp(along / 450.0F, 0.0F, 1.0F);
                    const auto v = static_cast<std::uint8_t>(22.0F + t * 55.0F);
                    set_pixel(static_cast<int>(x), static_cast<int>(y), v, v, v);
                }
            }
        }
    }

    void draw_1d_step_edge(float split_x, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
        const UINT sx = static_cast<UINT>(std::clamp(split_x, 0.0F, static_cast<float>(width)));
        for (UINT y = 0; y < height; ++y) {
            for (UINT x = sx; x < width; ++x) {
                set_pixel(static_cast<int>(x), static_cast<int>(y), r, g, b);
            }
        }
    }
};

struct CursorFixGpuRunner {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> alloc;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    HANDLE fence_event{nullptr};
    UINT64 fence_value{0};

    ComPtr<ID3D12RootSignature> root_sig;
    ComPtr<ID3D12PipelineState> detect_pso;
    ComPtr<ID3D12PipelineState> blobs_pso;
    ComPtr<ID3D12PipelineState> match_pso;
    ComPtr<ID3D12DescriptorHeap> heap;
    UINT desc_inc{0};

    ComPtr<ID3D12Resource> coarse_grid;
    ComPtr<ID3D12Resource> blobs_buf;
    ComPtr<ID3D12Resource> track_buf;
    ComPtr<ID3D12Resource> track_readback;

    ~CursorFixGpuRunner() {
        if (fence_event) CloseHandle(fence_event);
    }

    ComPtr<ID3D12Resource> create_buffer(
        UINT64 bytes, D3D12_HEAP_TYPE heap_type, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = heap_type;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = bytes;
        d.Height = 1;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = DXGI_FORMAT_UNKNOWN;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = flags;
        ComPtr<ID3D12Resource> res;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&res)))) {
            return nullptr;
        }
        return res;
    }

    ComPtr<ID3D12Resource> create_tex2d_array(
        UINT w, UINT h, DXGI_FORMAT fmt, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state) {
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
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, state, nullptr, IID_PPV_ARGS(&res)))) {
            return nullptr;
        }
        return res;
    }

    static D3D12_RESOURCE_BARRIER transition_barrier(
        ID3D12Resource* res, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = res;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = before;
        b.Transition.StateAfter = after;
        return b;
    }

    bool init() {
        ComPtr<ID3D12Debug> debug;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) {
            debug->EnableDebugLayer();
            std::printf("D3D12 debug layer enabled\n");
        }
        ComPtr<IDXGIFactory4> factory;
        if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) { std::fprintf(stderr, "CreateDXGIFactory1 failed\n"); return false; }
        const bool force_warp = std::getenv("XRFG_TEST_WARP") != nullptr;
        if (!force_warp) {
            D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
        }
        if (!device) {
            ComPtr<IDXGIAdapter> warp;
            if (FAILED(factory->EnumWarpAdapter(IID_PPV_ARGS(&warp)))) { std::fprintf(stderr, "EnumWarpAdapter failed\n"); return false; }
            if (FAILED(D3D12CreateDevice(warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) { std::fprintf(stderr, "D3D12CreateDevice failed\n"); return false; }
            std::printf("Using D3D12 WARP adapter\n");
        } else {
            std::printf("Using default hardware D3D12 adapter\n");
        }
        ComPtr<ID3D12InfoQueue> iq;
        if (SUCCEEDED(device.As(&iq))) {
            iq->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_CORRUPTION, FALSE);
            iq->SetBreakOnSeverity(D3D12_MESSAGE_SEVERITY_ERROR, FALSE);
        }

        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        if (FAILED(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)))) { std::fprintf(stderr, "CreateCommandQueue failed\n"); return false; }
        if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)))) { std::fprintf(stderr, "CreateCommandAllocator failed\n"); return false; }
        if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list)))) { std::fprintf(stderr, "CreateCommandList failed\n"); return false; }
        list->Close();

        if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) { std::fprintf(stderr, "CreateFence failed\n"); return false; }
        fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!fence_event) return false;

        D3D12_DESCRIPTOR_RANGE srv_range{};
        srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srv_range.NumDescriptors = kSrvCount;
        srv_range.BaseShaderRegister = 0;

        D3D12_DESCRIPTOR_RANGE uav_range{};
        uav_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uav_range.NumDescriptors = kUavCount;
        uav_range.BaseShaderRegister = 0;

        std::array<D3D12_ROOT_PARAMETER, 3> params{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable = {1, &srv_range};
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = {1, &uav_range};
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[2].Constants.ShaderRegister = 0;
        params[2].Constants.Num32BitValues = sizeof(CursorFixConstants) / sizeof(UINT);
        params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxLOD = D3D12_FLOAT32_MAX;
        sampler.ShaderRegister = 0;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC root_desc{};
        root_desc.NumParameters = static_cast<UINT>(params.size());
        root_desc.pParameters = params.data();
        root_desc.NumStaticSamplers = 1;
        root_desc.pStaticSamplers = &sampler;

        ComPtr<ID3DBlob> serialized, error;
        if (FAILED(D3D12SerializeRootSignature(&root_desc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &error))) {
            return false;
        }
        if (FAILED(device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(),
                IID_PPV_ARGS(&root_sig)))) {
            return false;
        }

        D3D12_COMPUTE_PIPELINE_STATE_DESC cs{};
        cs.pRootSignature = root_sig.Get();
        cs.CS = {g_xrfg_cursor_fix_detect_shader, sizeof(g_xrfg_cursor_fix_detect_shader)};
        if (FAILED(device->CreateComputePipelineState(&cs, IID_PPV_ARGS(&detect_pso)))) return false;
        cs.CS = {g_xrfg_cursor_fix_blobs_shader, sizeof(g_xrfg_cursor_fix_blobs_shader)};
        if (FAILED(device->CreateComputePipelineState(&cs, IID_PPV_ARGS(&blobs_pso)))) return false;
        cs.CS = {g_xrfg_cursor_fix_match_shader, sizeof(g_xrfg_cursor_fix_match_shader)};
        if (FAILED(device->CreateComputePipelineState(&cs, IID_PPV_ARGS(&match_pso)))) return false;

        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.NumDescriptors = kSrvCount + kUavCount;
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)))) return false;
        desc_inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

        coarse_grid = create_tex2d_array(kGridSize, kGridSize, DXGI_FORMAT_R32_UINT,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        blobs_buf = create_buffer(kBlobsBytes, D3D12_HEAP_TYPE_DEFAULT,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        track_buf = create_buffer(kMaxViews * kTrackStride, D3D12_HEAP_TYPE_DEFAULT,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
        track_readback = create_buffer(kMaxViews * kTrackStride, D3D12_HEAP_TYPE_READBACK,
            D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        return coarse_grid && blobs_buf && track_buf && track_readback;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle(UINT i) const {
        auto h = heap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(i) * desc_inc;
        return h;
    }

    D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle(UINT i) const {
        auto h = heap->GetGPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<UINT64>(i) * desc_inc;
        return h;
    }

    CursorTrackCpu run_track(
        const ImageRGBA8& prev_img,
        const ImageRGBA8& curr_img,
        const CursorFixConstants& constants,
        UINT mv_width = 0,
        UINT mv_height = 0) {
        const UINT w = prev_img.width;
        const UINT h = prev_img.height;
        const UINT pitch = align256(w * 4U);
        const UINT64 upload_bytes = static_cast<UINT64>(pitch) * h;

        auto prev_tex = create_tex2d_array(w, h, DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        auto curr_tex = create_tex2d_array(w, h, DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        auto up_prev = create_buffer(upload_bytes, D3D12_HEAP_TYPE_UPLOAD,
            D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
        auto up_curr = create_buffer(upload_bytes, D3D12_HEAP_TYPE_UPLOAD,
            D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
        if (!prev_tex || !curr_tex || !up_prev || !up_curr) {
            std::fprintf(stderr, "Failed to allocate textures/upload buffers for %ux%u\n", w, h);
            std::abort();
        }

        auto copy_to_upload = [&](ID3D12Resource* up, const ImageRGBA8& img) {
            std::uint8_t* dst = nullptr;
            up->Map(0, nullptr, reinterpret_cast<void**>(&dst));
            for (UINT y = 0; y < h; ++y) {
                std::memcpy(dst + static_cast<std::size_t>(y) * pitch,
                    img.pixels.data() + static_cast<std::size_t>(y) * w * 4U,
                    static_cast<std::size_t>(w) * 4U);
            }
            up->Unmap(0, nullptr);
        };
        copy_to_upload(up_prev.Get(), prev_img);
        copy_to_upload(up_curr.Get(), curr_img);

        ComPtr<ID3D12Resource> mv_tex;
        ComPtr<ID3D12Resource> up_mv;
        const bool has_mv = mv_width > 0U && mv_height > 0U;
        UINT mv_pitch = 0U;
        if (has_mv) {
            mv_pitch = align256(mv_width * 8U);
            mv_tex = create_tex2d_array(mv_width, mv_height, DXGI_FORMAT_R32G32_FLOAT,
                D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
            up_mv = create_buffer(static_cast<UINT64>(mv_pitch) * mv_height, D3D12_HEAP_TYPE_UPLOAD,
                D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
            void* p = nullptr;
            up_mv->Map(0, nullptr, &p);
            std::memset(p, 0, static_cast<std::size_t>(mv_pitch) * mv_height);
            up_mv->Unmap(0, nullptr);
        }

        // Populate descriptors t0..t7 and u0..u2.
        D3D12_SHADER_RESOURCE_VIEW_DESC color_srv{};
        color_srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        color_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        color_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        color_srv.Texture2DArray.MipLevels = 1;
        color_srv.Texture2DArray.ArraySize = 1;
        device->CreateShaderResourceView(prev_tex.Get(), &color_srv, cpu_handle(0));
        device->CreateShaderResourceView(curr_tex.Get(), &color_srv, cpu_handle(1));

        D3D12_SHADER_RESOURCE_VIEW_DESC mv_srv{};
        mv_srv.Format = has_mv ? DXGI_FORMAT_R32G32_FLOAT : DXGI_FORMAT_R16G16_FLOAT;
        mv_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        mv_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        mv_srv.Texture2DArray.MipLevels = 1;
        mv_srv.Texture2DArray.ArraySize = 1;
        device->CreateShaderResourceView(has_mv ? mv_tex.Get() : nullptr, &mv_srv, cpu_handle(2));

        D3D12_SHADER_RESOURCE_VIEW_DESC grid_srv{};
        grid_srv.Format = DXGI_FORMAT_R32_UINT;
        grid_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        grid_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        grid_srv.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(coarse_grid.Get(), &grid_srv, cpu_handle(3));

        D3D12_SHADER_RESOURCE_VIEW_DESC blobs_srv{};
        blobs_srv.Format = DXGI_FORMAT_R32_TYPELESS;
        blobs_srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        blobs_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        blobs_srv.Buffer.NumElements = kBlobsBytes / 4U;
        blobs_srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        device->CreateShaderResourceView(blobs_buf.Get(), &blobs_srv, cpu_handle(4));

        D3D12_SHADER_RESOURCE_VIEW_DESC track_srv{};
        track_srv.Format = DXGI_FORMAT_UNKNOWN;
        track_srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        track_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        track_srv.Buffer.NumElements = kMaxViews;
        track_srv.Buffer.StructureByteStride = kTrackStride;
        device->CreateShaderResourceView(track_buf.Get(), &track_srv, cpu_handle(5));

        D3D12_SHADER_RESOURCE_VIEW_DESC region_srv{};
        region_srv.Format = DXGI_FORMAT_R32_TYPELESS;
        region_srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        region_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        region_srv.Buffer.NumElements = 32U;
        region_srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        device->CreateShaderResourceView(nullptr, &region_srv, cpu_handle(6));

        D3D12_SHADER_RESOURCE_VIEW_DESC inset_srv{};
        inset_srv.Format = DXGI_FORMAT_R16G16_FLOAT;
        inset_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        inset_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        inset_srv.Texture2DArray.MipLevels = 1;
        inset_srv.Texture2DArray.ArraySize = 1;
        device->CreateShaderResourceView(nullptr, &inset_srv, cpu_handle(7));

        D3D12_UNORDERED_ACCESS_VIEW_DESC grid_uav{};
        grid_uav.Format = DXGI_FORMAT_R32_UINT;
        grid_uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(coarse_grid.Get(), nullptr, &grid_uav, cpu_handle(kSrvCount + 0U));

        D3D12_UNORDERED_ACCESS_VIEW_DESC blobs_uav{};
        blobs_uav.Format = DXGI_FORMAT_R32_TYPELESS;
        blobs_uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        blobs_uav.Buffer.NumElements = kBlobsBytes / 4U;
        blobs_uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device->CreateUnorderedAccessView(blobs_buf.Get(), nullptr, &blobs_uav, cpu_handle(kSrvCount + 1U));

        D3D12_UNORDERED_ACCESS_VIEW_DESC track_uav{};
        track_uav.Format = DXGI_FORMAT_UNKNOWN;
        track_uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        track_uav.Buffer.NumElements = kMaxViews;
        track_uav.Buffer.StructureByteStride = kTrackStride;
        device->CreateUnorderedAccessView(track_buf.Get(), nullptr, &track_uav, cpu_handle(kSrvCount + 2U));

        alloc->Reset();
        list->Reset(alloc.Get(), nullptr);

        auto upload_tex = [&](ID3D12Resource* dst, ID3D12Resource* src, UINT tw, UINT th, DXGI_FORMAT fmt, UINT tp) {
            D3D12_TEXTURE_COPY_LOCATION dloc{};
            dloc.pResource = dst;
            dloc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_TEXTURE_COPY_LOCATION sloc{};
            sloc.pResource = src;
            sloc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            sloc.PlacedFootprint.Footprint = {fmt, tw, th, 1, tp};
            list->CopyTextureRegion(&dloc, 0, 0, 0, &sloc, nullptr);
        };
        upload_tex(prev_tex.Get(), up_prev.Get(), w, h, DXGI_FORMAT_R8G8B8A8_UNORM, pitch);
        upload_tex(curr_tex.Get(), up_curr.Get(), w, h, DXGI_FORMAT_R8G8B8A8_UNORM, pitch);
        if (has_mv) {
            upload_tex(mv_tex.Get(), up_mv.Get(), mv_width, mv_height, DXGI_FORMAT_R32G32_FLOAT, mv_pitch);
        }

        std::vector<D3D12_RESOURCE_BARRIER> pre;
        pre.push_back(transition_barrier(prev_tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
        pre.push_back(transition_barrier(curr_tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
        if (has_mv) {
            pre.push_back(transition_barrier(mv_tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
        }
        pre.push_back(transition_barrier(coarse_grid.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
        pre.push_back(transition_barrier(blobs_buf.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
        pre.push_back(transition_barrier(track_buf.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
        list->ResourceBarrier(static_cast<UINT>(pre.size()), pre.data());

        ID3D12DescriptorHeap* heaps[] = {heap.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(root_sig.Get());
        list->SetComputeRootDescriptorTable(0, gpu_handle(0));
        list->SetComputeRootDescriptorTable(1, gpu_handle(kSrvCount));
        list->SetComputeRoot32BitConstants(2, sizeof(CursorFixConstants) / sizeof(UINT), &constants, 0);

        const UINT groups = (kGridSize + 7U) / 8U;
        list->SetPipelineState(detect_pso.Get());
        list->Dispatch(groups, groups, 1);

        D3D12_RESOURCE_BARRIER post_detect[2]{};
        post_detect[0] = transition_barrier(coarse_grid.Get(),
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        post_detect[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        post_detect[1].UAV.pResource = blobs_buf.Get();
        list->ResourceBarrier(2, post_detect);

        list->SetPipelineState(blobs_pso.Get());
        list->Dispatch(groups, groups, 1);

        const auto post_blobs = transition_barrier(blobs_buf.Get(),
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        list->ResourceBarrier(1, &post_blobs);

        list->SetPipelineState(match_pso.Get());
        list->Dispatch(1, 1, 1);

        const auto to_copy = transition_barrier(track_buf.Get(),
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1, &to_copy);
        list->CopyResource(track_readback.Get(), track_buf.Get());

        // Reset persistent resources back to COMMON for the next test case.
        D3D12_RESOURCE_BARRIER reset_barriers[3]{
            transition_barrier(coarse_grid.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
            transition_barrier(blobs_buf.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
            transition_barrier(track_buf.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
        };
        list->ResourceBarrier(3, reset_barriers);
        const HRESULT close_hr = list->Close();
        if (FAILED(close_hr)) {
            std::fprintf(stderr, "list->Close failed hr=0x%08X\n", static_cast<unsigned>(close_hr));
            std::abort();
        }
        {
            ComPtr<ID3D12InfoQueue> iq;
            if (SUCCEEDED(device.As(&iq))) {
                const UINT64 n = iq->GetNumStoredMessages();
                for (UINT64 i = 0; i < n; ++i) {
                    SIZE_T len = 0;
                    iq->GetMessage(i, nullptr, &len);
                    std::vector<char> buf(len);
                    auto* msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
                    if (SUCCEEDED(iq->GetMessage(i, msg, &len))) {
                        std::fprintf(stderr, "[D3D12 %d] %s\n", static_cast<int>(msg->Severity), msg->pDescription);
                    }
                }
                iq->ClearStoredMessages();
            }
        }

        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        ++fence_value;
        queue->Signal(fence.Get(), fence_value);
        if (fence->GetCompletedValue() < fence_value) {
            fence->SetEventOnCompletion(fence_value, fence_event);
            WaitForSingleObject(fence_event, INFINITE);
        }

        CursorTrackCpu out{};
        const CursorTrackCpu* mapped = nullptr;
        const HRESULT map_hr = track_readback->Map(0, nullptr, reinterpret_cast<void**>(const_cast<CursorTrackCpu**>(&mapped)));
        if (FAILED(map_hr) || !mapped) {
            std::fprintf(stderr, "track_readback->Map failed hr=0x%08X\n", static_cast<unsigned>(map_hr));
            std::abort();
        }
        out = mapped[constants.eye_slot];
        track_readback->Unmap(0, nullptr);
        return out;
    }
};

CursorFixConstants make_constants(UINT w, UINT h, float fov_x_deg, float fov_y_deg, float mouse_dx, float mouse_dy) {
    CursorFixConstants c{};
    c.width = w;
    c.height = h;
    c.slice = 0;
    c.eye_slot = 0;
    c.target_rect = {0.0F, 0.0F, static_cast<float>(w), static_cast<float>(h)};
    c.source_rect = {0.0F, 0.0F, static_cast<float>(w), static_cast<float>(h)};
    const auto tan_fov = symmetric_tangents(fov_x_deg, fov_y_deg);
    c.target_tangents = tan_fov;
    c.source_tangents = tan_fov;
    c.target_to_source_rotation = {0.0F, 0.0F, 0.0F, 1.0F};
    c.synthetic_to_current_rotation = {0.0F, 0.0F, 0.0F, 1.0F};
    c.mouse_delta = {mouse_dx, mouse_dy};
    c.flags = (mouse_dx != 0.0F || mouse_dy != 0.0F) ? kFlagHasMouseDelta : 0U;
    c.fraction = 0.5F;
    c.sensitivity = 0.5F;
    c.max_size_fraction = 0.03F;
    c.tolerance = 0.5F;
    c.stereo_hint_y = -1.0F;
    return c;
}

void log_track(const char* name, const CursorTrackCpu& tr) {
    const UINT rej = tr.diag_packed & 255U;
    const float err = static_cast<float>((tr.diag_packed >> 8U) & 255U) / 255.0F;
    const float iou = static_cast<float>((tr.diag_packed >> 16U) & 255U) / 255.0F;
    const float cosv = static_cast<float>((tr.diag_packed >> 24U) & 255U) / 255.0F * 2.0F - 1.0F;
    std::printf("  %-44s valid=%u mode=%u blobs=%u rej=%u err=%.2f iou=%.2f cos=%.2f A=(%.1f,%.1f) B=(%.1f,%.1f) he=(%.1f,%.1f)\n",
        name, tr.valid, tr.mode, tr.blob_count, rej, err, iou, cosv,
        tr.posA_B[0], tr.posA_B[1], tr.posB[0], tr.posB[1], tr.half_extent[0], tr.half_extent[1]);
}

bool near_pos(const float actual[2], float ex, float ey, float tol_px) {
    return std::fabs(actual[0] - ex) <= tol_px && std::fabs(actual[1] - ey) <= tol_px;
}

// Test 1: Ghost self-collision repro (AnderK pid7068):
// Compact cursor moving by ~1.0 * max_half_px over a uniform cockpit panel.
// Old code (mA || mB) hit its own Frame-B ghost at u = +D and rejected with rej=5.
void test_ghost_self_collision(CursorFixGpuRunner& runner) {
    constexpr UINT W = 3200, H = 3200;
    // Horizontal move by +52 px (approx 1.0 * max_half_px at 104 deg FOV).
    {
        ImageRGBA8 prev(W, H, 56, 62, 68);
        ImageRGBA8 curr(W, H, 56, 62, 68);
        prev.draw_cursor_disc(1550.0F, 1600.0F, 18.0F, 18.0F);
        curr.draw_cursor_disc(1602.0F, 1600.0F, 18.0F, 18.0F);
        auto c = make_constants(W, H, 104.0F, 104.0F, 26.0F, 0.0F);
        auto tr = runner.run_track(prev, curr, c);
        log_track("ghost_self_collision_horizontal", tr);
        expect(tr.valid == 1U && tr.mode == 1U, "ghost_self_collision_horizontal must lock in mode 1");
        expect(near_pos(tr.posA_B, 1550.0F, 1600.0F, 5.0F), "ghost_self_collision_horizontal posA_B accurate");
        expect(near_pos(tr.posB, 1602.0F, 1600.0F, 5.0F), "ghost_self_collision_horizontal posB accurate");
    }
    // Vertical move by +52 px.
    {
        ImageRGBA8 prev(W, H, 56, 62, 68);
        ImageRGBA8 curr(W, H, 56, 62, 68);
        prev.draw_cursor_disc(1600.0F, 1550.0F, 18.0F, 18.0F);
        curr.draw_cursor_disc(1600.0F, 1602.0F, 18.0F, 18.0F);
        auto c = make_constants(W, H, 104.0F, 104.0F, 0.0F, 26.0F);
        auto tr = runner.run_track(prev, curr, c);
        log_track("ghost_self_collision_vertical", tr);
        expect(tr.valid == 1U && tr.mode == 1U, "ghost_self_collision_vertical must lock in mode 1");
        expect(near_pos(tr.posA_B, 1600.0F, 1550.0F, 5.0F), "ghost_self_collision_vertical posA_B accurate");
        expect(near_pos(tr.posB, 1600.0F, 1602.0F, 5.0F), "ghost_self_collision_vertical posB accurate");
    }
}

// Test 2: Narrow / cropped FOV (75 deg at 2400x2400):
// A 2.4 deg VR cursor has 38 px radius (> old 3% max_half_px = 36 px / 0.88 kill = 31.7 px).
void test_narrow_fov(CursorFixGpuRunner& runner) {
    constexpr UINT W = 2400, H = 2400;
    ImageRGBA8 prev(W, H, 48, 54, 62);
    ImageRGBA8 curr(W, H, 48, 54, 62);
    prev.draw_cursor_disc(1100.0F, 1200.0F, 38.0F, 38.0F);
    curr.draw_cursor_disc(1220.0F, 1220.0F, 38.0F, 38.0F);
    auto c = make_constants(W, H, 75.0F, 75.0F, 30.0F, 5.0F);
    auto tr = runner.run_track(prev, curr, c);
    log_track("narrow_fov_75deg", tr);
    expect(tr.valid == 1U && tr.mode == 1U, "narrow_fov_75deg must lock with angular FOV scaling");
    expect(near_pos(tr.posA_B, 1100.0F, 1200.0F, 6.0F), "narrow_fov_75deg posA_B accurate");
    expect(near_pos(tr.posB, 1220.0F, 1220.0F, 6.0F), "narrow_fov_75deg posB accurate");
}

// Test 3: Non-square & high-res headsets:
// A) 4312x5100 (Pimax Crystal Light aspect) with thin 10 px stroke cursor + mv_pitch = 1.5
// B) 3200x2000 wide 140x95 deg aspect
void test_nonsquare_and_highres(CursorFixGpuRunner& runner) {
    // Sub-case A: 4312x5100, 105x105 deg, thin stroke cursor (half_thick=5 px -> 10 px stroke).
    // Under old linear r_jit (2.55 * 2.0..3.5 = 5.1..8.9 px), thin strokes get eroded.
    {
        constexpr UINT W = 4312, H = 5100;
        constexpr UINT MVW = 2875, MVH = 3400; // mv_pitch = 1.5
        ImageRGBA8 prev(W, H, 46, 52, 60);
        ImageRGBA8 curr(W, H, 46, 52, 60);
        prev.draw_thin_cross_cursor(2050.0F, 2500.0F, 26.0F, 30.0F, 5.0F);
        curr.draw_thin_cross_cursor(2210.0F, 2450.0F, 26.0F, 30.0F, 5.0F);
        auto c = make_constants(W, H, 105.0F, 105.0F, 32.0F, -10.0F);
        c.flags |= kFlagHasGameMotion;
        c.game_motion_rect = {0.0F, 0.0F, static_cast<float>(MVW), static_cast<float>(MVH)};
        c.motion_output_rect = {0.0F, 0.0F, static_cast<float>(W), static_cast<float>(H)};
        c.game_motion_scale = {1.0F, 1.0F};
        auto tr = runner.run_track(prev, curr, c, MVW, MVH);
        log_track("nonsquare_5k_thin_cursor", tr);
        expect(tr.valid == 1U && tr.mode == 1U, "nonsquare_5k_thin_cursor must lock with bounded r_jit");
        expect(near_pos(tr.posA_B, 2050.0F, 2500.0F, 7.0F), "nonsquare_5k_thin_cursor posA_B accurate");
        expect(near_pos(tr.posB, 2210.0F, 2450.0F, 7.0F), "nonsquare_5k_thin_cursor posB accurate");
    }
    // Sub-case B: 3200x2000 wide 140x95 deg eye.
    {
        constexpr UINT W = 3200, H = 2000;
        ImageRGBA8 prev(W, H, 50, 56, 64);
        ImageRGBA8 curr(W, H, 50, 56, 64);
        prev.draw_cursor_disc(1500.0F, 980.0F, 22.0F, 20.0F);
        curr.draw_cursor_disc(1610.0F, 1020.0F, 22.0F, 20.0F);
        auto c = make_constants(W, H, 140.0F, 95.0F, 28.0F, 10.0F);
        auto tr = runner.run_track(prev, curr, c);
        log_track("wide_fov_140x95_nonsquare", tr);
        expect(tr.valid == 1U && tr.mode == 1U, "wide_fov_140x95_nonsquare must lock");
        expect(near_pos(tr.posA_B, 1500.0F, 980.0F, 5.0F), "wide_fov_140x95_nonsquare posA_B accurate");
        expect(near_pos(tr.posB, 1610.0F, 1020.0F, 5.0F), "wide_fov_140x95_nonsquare posB accurate");
    }
}

// Test 4: Low-resolution pixel floor (1440x1440, 105 deg FOV):
// Fixed-pixel 38 px diameter UI cursor (radius 19 px, right at old 0.88 * 21.6 = 19.0 px cutoff).
void test_low_res_floor(CursorFixGpuRunner& runner) {
    constexpr UINT W = 1440, H = 1440;
    ImageRGBA8 prev(W, H, 50, 56, 64);
    ImageRGBA8 curr(W, H, 50, 56, 64);
    prev.draw_cursor_disc(680.0F, 720.0F, 19.0F, 19.0F);
    curr.draw_cursor_disc(750.0F, 720.0F, 19.0F, 19.0F);
    auto c = make_constants(W, H, 105.0F, 105.0F, 20.0F, 0.0F);
    auto tr = runner.run_track(prev, curr, c);
    log_track("low_res_1440_pixel_floor", tr);
    expect(tr.valid == 1U && tr.mode == 1U, "low_res_1440_pixel_floor must lock with low-res pixel floor");
    expect(near_pos(tr.posA_B, 680.0F, 720.0F, 4.0F), "low_res_1440_pixel_floor posA_B accurate");
    expect(near_pos(tr.posB, 750.0F, 720.0F, 4.0F), "low_res_1440_pixel_floor posB accurate");
}

// Test 5 (CRITICAL REGRESSION GUARD for v1338 / v1365):
// Translating 1D cockpit window frame / strut edges with active MouseDelta MUST be strictly rejected!
void test_1d_cockpit_edges_rejected(CursorFixGpuRunner& runner) {
    constexpr UINT W = 2400, H = 2400;

    // 5a: Vertical cockpit pillar translating horizontally (+44 px) with matching horizontal MouseDelta.
    {
        ImageRGBA8 prev(W, H, 218, 232, 246); // bright sky
        ImageRGBA8 curr(W, H, 218, 232, 246);
        prev.draw_1d_bar(1.0F, 0.0F, 1180.0F, 12.0F, 24, 28, 32); // dark cockpit strut (non-black so HAM doesn't hide it)
        curr.draw_1d_bar(1.0F, 0.0F, 1224.0F, 12.0F, 24, 28, 32);
        auto c = make_constants(W, H, 105.0F, 105.0F, 22.0F, 0.0F);
        auto tr = runner.run_track(prev, curr, c);
        log_track("1d_edge_vertical_strut_reject", tr);
        expect(tr.valid == 0U, "1d_edge_vertical_strut MUST be rejected (valid == 0)");
    }

    // 5b: Horizontal glareshield / window frame bar translating vertically (+44 px).
    {
        ImageRGBA8 prev(W, H, 218, 232, 246);
        ImageRGBA8 curr(W, H, 218, 232, 246);
        prev.draw_1d_bar(0.0F, 1.0F, 1180.0F, 12.0F, 24, 28, 32);
        curr.draw_1d_bar(0.0F, 1.0F, 1224.0F, 12.0F, 24, 28, 32);
        auto c = make_constants(W, H, 105.0F, 105.0F, 0.0F, 22.0F);
        auto tr = runner.run_track(prev, curr, c);
        log_track("1d_edge_horizontal_bar_reject", tr);
        expect(tr.valid == 0U, "1d_edge_horizontal_bar MUST be rejected (valid == 0)");
    }

    // 5c: Diagonal (45 deg) canopy frame strut translating perpendicular (+32, +32).
    {
        ImageRGBA8 prev(W, H, 218, 232, 246);
        ImageRGBA8 curr(W, H, 218, 232, 246);
        constexpr float kInvSqrt2 = 0.70710678F;
        prev.draw_1d_bar(kInvSqrt2, kInvSqrt2, 1680.0F, 12.0F, 24, 28, 32);
        curr.draw_1d_bar(kInvSqrt2, kInvSqrt2, 1725.0F, 12.0F, 24, 28, 32);
        auto c = make_constants(W, H, 105.0F, 105.0F, 16.0F, 16.0F);
        auto tr = runner.run_track(prev, curr, c);
        log_track("1d_edge_diagonal_strut_reject", tr);
        expect(tr.valid == 0U, "1d_edge_diagonal_strut MUST be rejected (valid == 0)");
    }

    // 5d: High-contrast sky/cockpit step edge shifting horizontally (+44 px).
    {
        ImageRGBA8 prev(W, H, 218, 232, 246);
        ImageRGBA8 curr(W, H, 218, 232, 246);
        prev.draw_1d_step_edge(1180.0F, 26, 30, 34);
        curr.draw_1d_step_edge(1224.0F, 26, 30, 34);
        auto c = make_constants(W, H, 105.0F, 105.0F, 22.0F, 0.0F);
        auto tr = runner.run_track(prev, curr, c);
        log_track("1d_edge_step_boundary_reject", tr);
        expect(tr.valid == 0U, "1d_edge_step_boundary MUST be rejected (valid == 0)");
    }

    // 5e: Center-peaked vertical cockpit window strut shifted by 96 px (outside CursorBlobsCS
    // ring_r so both center-of-screen blobs enter CursorMatchCS, directly stressing the final
    // bbox outer-ring rejection at uv ~ 0.5 -- the exact v1338 / v1365 false-lock failure mode).
    {
        ImageRGBA8 prev(W, H, 218, 232, 246);
        ImageRGBA8 curr(W, H, 218, 232, 246);
        prev.draw_1d_bar_peaked(1.0F, 0.0F, 1152.0F, 10.0F, 1152.0F, 1200.0F);
        curr.draw_1d_bar_peaked(1.0F, 0.0F, 1248.0F, 10.0F, 1248.0F, 1200.0F);
        auto c = make_constants(W, H, 105.0F, 105.0F, 48.0F, 0.0F);
        auto tr = runner.run_track(prev, curr, c);
        log_track("1d_edge_center_peaked_vertical", tr);
        expect(tr.valid == 0U, "1d_edge_center_peaked_vertical MUST be rejected (valid == 0)");
        expect(tr.blob_count >= 2U, "1d_edge_center_peaked_vertical must exercise blob matching");
    }

    // 5f: Center-peaked diagonal cockpit strut (exercises outer-ring rejection diagonally).
    {
        ImageRGBA8 prev(W, H, 218, 232, 246);
        ImageRGBA8 curr(W, H, 218, 232, 246);
        constexpr float kInvSqrt2 = 0.70710678F;
        prev.draw_1d_bar_peaked(kInvSqrt2, kInvSqrt2, 1640.0F, 10.0F, 1160.0F, 1160.0F);
        curr.draw_1d_bar_peaked(kInvSqrt2, kInvSqrt2, 1740.0F, 10.0F, 1230.0F, 1230.0F);
        auto c = make_constants(W, H, 105.0F, 105.0F, 35.0F, 35.0F);
        auto tr = runner.run_track(prev, curr, c);
        log_track("1d_edge_center_peaked_diagonal", tr);
        expect(tr.valid == 0U, "1d_edge_center_peaked_diagonal MUST be rejected (valid == 0)");
        expect(tr.blob_count >= 2U, "1d_edge_center_peaked_diagonal must exercise blob matching");
    }
}

// Test 6: Slow overlapping move (track_mode == 2 continuation with PrevCursorWeight = 1.0).
void test_slow_overlapping_move(CursorFixGpuRunner& runner) {
    constexpr UINT W = 2000, H = 2000;
    ImageRGBA8 prev(W, H, 52, 58, 66);
    ImageRGBA8 curr(W, H, 52, 58, 66);
    prev.draw_cursor_disc(1000.0F, 1000.0F, 18.0F, 18.0F);
    curr.draw_cursor_disc(1010.0F, 1000.0F, 18.0F, 18.0F);
    auto c = make_constants(W, H, 105.0F, 105.0F, 10.0F, 0.0F);
    c.prev_cursor_pos = {1000.0F, 1000.0F};
    c.prev_cursor_weight = 1.0F;
    auto tr = runner.run_track(prev, curr, c);
    log_track("slow_overlapping_move_mode2", tr);
    expect(tr.valid == 1U && tr.mode == 2U, "slow_overlapping_move_mode2 must lock in mode 2");
}

// Test 7: Degenerate/zero tangents must gracefully fall back to TargetRect.zw * MaxSizeFraction * 0.5.
void test_degenerate_tangents_fallback(CursorFixGpuRunner& runner) {
    constexpr UINT W = 2000, H = 2000;
    constexpr UINT MVW = 1000, MVH = 1000;
    ImageRGBA8 prev(W, H, 52, 58, 66);
    ImageRGBA8 curr(W, H, 52, 58, 66);
    prev.draw_cursor_disc(960.0F, 1000.0F, 14.0F, 14.0F);
    curr.draw_cursor_disc(1020.0F, 1000.0F, 14.0F, 14.0F);
    auto c = make_constants(W, H, 105.0F, 105.0F, 20.0F, 0.0F);
    c.target_tangents = {0.0F, 0.0F, 0.0F, 0.0F};
    c.source_tangents = {0.0F, 0.0F, 0.0F, 0.0F};
    c.flags |= kFlagHasGameMotion;
    c.game_motion_rect = {0.0F, 0.0F, static_cast<float>(MVW), static_cast<float>(MVH)};
    c.motion_output_rect = {0.0F, 0.0F, static_cast<float>(W), static_cast<float>(H)};
    c.game_motion_scale = {1.0F, 1.0F};
    auto tr = runner.run_track(prev, curr, c, MVW, MVH);
    log_track("degenerate_tangents_fallback", tr);
    expect(tr.valid == 1U && tr.mode == 1U, "degenerate_tangents_fallback must lock cleanly");
}

// Test 8: Dark cockpit footwell/seat shadows + small/short-move 6K cursors (pid45952 regression):
// A) Dark shadow background (1/255 = 0.00392 < old 0.004 is_pure_black threshold) at 6284x5292
// B) Far small 15 px cursor moving only 12 px at 6284x5292 (< old 15.7 px min pair distance)
// C) Small hollow ring cursor (r=16/10 px) moving 68 px at 6284x5292 (Pass-1b tight centroid refinement)
void test_dark_shadow_and_small_far_6k(CursorFixGpuRunner& runner) {
    constexpr UINT W = 6284, H = 5292;
    // Sub-case A: dark shadow (1, 1, 1) background in central cockpit footwell / seat.
    {
        ImageRGBA8 prev(W, H, 1, 1, 1);
        ImageRGBA8 curr(W, H, 1, 1, 1);
        prev.draw_cursor_disc(3100.0F, 2700.0F, 22.0F, 22.0F);
        curr.draw_cursor_disc(3190.0F, 2700.0F, 22.0F, 22.0F);
        auto c = make_constants(W, H, 105.0F, 100.0F, 30.0F, 0.0F);
        auto tr = runner.run_track(prev, curr, c);
        log_track("dark_footwell_shadow_6k", tr);
        expect(tr.valid == 1U && tr.mode == 1U, "dark_footwell_shadow_6k must lock over dark non-HAM shadows");
        expect(near_pos(tr.posA_B, 3100.0F, 2700.0F, 6.0F), "dark_footwell_shadow_6k posA_B accurate");
        expect(near_pos(tr.posB, 3190.0F, 2700.0F, 6.0F), "dark_footwell_shadow_6k posB accurate");
    }
    // Sub-case B: small 15 px far cursor moving only 10 px (< old 11.0 px Phase-B step at 6K).
    {
        ImageRGBA8 prev(W, H, 12, 14, 16);
        ImageRGBA8 curr(W, H, 12, 14, 16);
        prev.draw_cursor_disc(3050.0F, 2850.0F, 15.0F, 15.0F);
        curr.draw_cursor_disc(3050.0F, 2840.0F, 15.0F, 15.0F);
        auto c = make_constants(W, H, 105.0F, 100.0F, 0.0F, -10.0F);
        c.prev_cursor_pos = {3050.0F, 2850.0F};
        c.prev_cursor_weight = 1.0F;
        auto tr = runner.run_track(prev, curr, c);
        log_track("far_small_cursor_overlap_6k_mode2", tr);
        expect(tr.valid == 1U && tr.mode == 2U, "far_small_cursor_overlap_6k_mode2 must lock in mode 2 on 10 px move at 6K");
    }
    // Sub-case C: small hollow ring cursor (r=16/10 px) moving 68 px at 6284x5292 over dark shadow.
    {
        ImageRGBA8 prev(W, H, 2, 2, 3);
        ImageRGBA8 curr(W, H, 2, 2, 3);
        prev.draw_cursor_ring(3884.0F, 2723.0F, 16.0F, 10.0F);
        curr.draw_cursor_ring(3818.0F, 2740.0F, 16.0F, 10.0F);
        auto c = make_constants(W, H, 105.0F, 100.0F, -30.0F, 8.0F);
        auto tr = runner.run_track(prev, curr, c);
        log_track("small_ring_cursor_6k", tr);
        expect(tr.valid == 1U && tr.mode == 1U, "small_ring_cursor_6k must lock cleanly with overlap color error + Pass-1b refinement");
        expect(near_pos(tr.posA_B, 3884.0F, 2723.0F, 6.0F), "small_ring_cursor_6k posA_B accurate");
        expect(near_pos(tr.posB, 3818.0F, 2740.0F, 6.0F), "small_ring_cursor_6k posB accurate");
    }
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    std::printf("Initializing D3D12 cursor fix test runner...\n");
    CursorFixGpuRunner runner;
    if (!runner.init()) {
        std::fprintf(stderr, "Failed to initialize D3D12 cursor fix test runner\n");
        return EXIT_FAILURE;
    }

    std::printf("Running cursor_fix.hlsl D3D12 regression tests...\n");
    test_ghost_self_collision(runner);
    test_narrow_fov(runner);
    test_nonsquare_and_highres(runner);
    test_low_res_floor(runner);
    test_1d_cockpit_edges_rejected(runner);
    test_slow_overlapping_move(runner);
    test_degenerate_tangents_fallback(runner);
    test_dark_shadow_and_small_far_6k(runner);

    if (g_failures != 0) {
        std::fprintf(stderr, "FAILED: %d assertion(s) failed\n", g_failures);
        return EXIT_FAILURE;
    }
    std::printf("PASS: all cursor_fix D3D12 regression tests passed.\n");
    return EXIT_SUCCESS;
}
