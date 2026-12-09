#include "foveated_d3d12_shaders.hpp"
#include "foveated_engine_common.hpp"
#include "foveated_openxr_layer.hpp"

#include "xrfg/foveated_dlss.hpp"
#include "xrfg/foveated_math.hpp"

#include <d3d12.h>
#include <dxgi1_4.h>
#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <share.h>
#include <string>
#include <unordered_map>
#include <vector>

namespace xrfg::foveated {
namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT kHeapSlices = 256;
constexpr UINT kDescriptorsPerSlice = 16;
constexpr UINT kTotalDescriptors = kHeapSlices * kDescriptorsPerSlice;
constexpr std::uint64_t kRetireDelayEvals = 8;
constexpr ULONGLONG kRebuildDebounceMs = 250;

// ---- Format helpers ---------------------------------------------------------

DXGI_FORMAT srv_format_for_color(DXGI_FORMAT fmt, bool hdr) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:     return hdr ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R11G11B10_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return fmt;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

DXGI_FORMAT srv_format_for_depth(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_D32_FLOAT:
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
    case DXGI_FORMAT_R32G8X24_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    case DXGI_FORMAT_D24_UNORM_S8_UINT:
    case DXGI_FORMAT_R24G8_TYPELESS:
    case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
    case DXGI_FORMAT_D16_UNORM:
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_UNORM:
        return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R16_FLOAT:
        return DXGI_FORMAT_R16_FLOAT;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

DXGI_FORMAT srv_format_for_mv(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R16G16_TYPELESS:
    case DXGI_FORMAT_R16G16_FLOAT:
        return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R16G16_SNORM:
        return DXGI_FORMAT_R16G16_SNORM;
    case DXGI_FORMAT_R16G16_UNORM:
        return DXGI_FORMAT_R16G16_UNORM;
    case DXGI_FORMAT_R32G32_TYPELESS:
    case DXGI_FORMAT_R32G32_FLOAT:
        return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_SNORM:
        return DXGI_FORMAT_R16G16B16A16_SNORM;
    case DXGI_FORMAT_R16G16B16A16_UNORM:
        return DXGI_FORMAT_R16G16B16A16_UNORM;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
        return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R8G8_SNORM:
        return DXGI_FORMAT_R8G8_SNORM;
    case DXGI_FORMAT_R8G8_UNORM:
        return DXGI_FORMAT_R8G8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_SNORM:
        return DXGI_FORMAT_R8G8B8A8_SNORM;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

DXGI_FORMAT srv_format_for_bias(DXGI_FORMAT fmt) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R8_TYPELESS:
    case DXGI_FORMAT_R8_UNORM:
        return DXGI_FORMAT_R8_UNORM;
    case DXGI_FORMAT_R16_TYPELESS:
    case DXGI_FORMAT_R16_FLOAT:
        return DXGI_FORMAT_R16_FLOAT;
    case DXGI_FORMAT_R16_UNORM:
        return DXGI_FORMAT_R16_UNORM;
    case DXGI_FORMAT_R32_TYPELESS:
    case DXGI_FORMAT_R32_FLOAT:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

DXGI_FORMAT uav_format_for_output(DXGI_FORMAT fmt, bool hdr) noexcept {
    switch (fmt) {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_UNORM:
        return DXGI_FORMAT_R16G16B16A16_UNORM;
    case DXGI_FORMAT_R11G11B10_FLOAT:
        return DXGI_FORMAT_R11G11B10_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
        return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
        return hdr ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

// ---- NGX Core Parameter Allocator -------------------------------------------

using PFN_GetCapParams = NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter**);
using PFN_AllocParams = NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter**);
using PFN_DestroyParams = NVSDK_NGX_Result (*)(NVSDK_NGX_Parameter*);

struct NgxParamApi {
    PFN_GetCapParams get_cap{};
    PFN_AllocParams alloc{};
    PFN_DestroyParams destroy{};

    bool resolve() noexcept {
        if ((get_cap || alloc) && destroy) return true;
        const HMODULE core = GetModuleHandleW(L"_nvngx.dll");
        if (!core) return false;
        get_cap = reinterpret_cast<PFN_GetCapParams>(GetProcAddress(core, "NVSDK_NGX_D3D12_GetCapabilityParameters"));
        alloc = reinterpret_cast<PFN_AllocParams>(GetProcAddress(core, "NVSDK_NGX_D3D12_AllocateParameters"));
        destroy = reinterpret_cast<PFN_DestroyParams>(GetProcAddress(core, "NVSDK_NGX_D3D12_DestroyParameters"));
        return (get_cap || alloc) && destroy;
    }

    NVSDK_NGX_Parameter* allocate() noexcept {
        if (!resolve()) return nullptr;
        NVSDK_NGX_Parameter* params = nullptr;
        if (get_cap && NVSDK_NGX_SUCCEED(get_cap(&params)) && params) return params;
        params = nullptr;
        if (alloc && NVSDK_NGX_SUCCEED(alloc(&params)) && params) return params;
        return nullptr;
    }

    void release(NVSDK_NGX_Parameter* params) noexcept {
        if (params && destroy) destroy(params);
    }
};

template <class T>
bool try_get(const NVSDK_NGX_Parameter* p, const char* name, T& out) noexcept {
    if (!p) return false;
    T value{};
    if (NVSDK_NGX_FAILED(p->Get(name, &value))) return false;
    out = value;
    return true;
}

template <class T>
T get_or(const NVSDK_NGX_Parameter* p, const char* name, T fallback = {}) noexcept {
    T value = fallback;
    if (p) static_cast<void>(p->Get(name, &value));
    return value;
}

int infer_perf_quality(std::uint32_t in_w, std::uint32_t out_w) noexcept {
    if (out_w == 0) return NVSDK_NGX_PerfQuality_Value_MaxQuality;
    const float ratio = static_cast<float>(in_w) / static_cast<float>(out_w);
    if (ratio >= 0.95f) return NVSDK_NGX_PerfQuality_Value_DLAA;
    if (ratio >= 0.62f) return NVSDK_NGX_PerfQuality_Value_MaxQuality;
    if (ratio >= 0.54f) return NVSDK_NGX_PerfQuality_Value_Balanced;
    if (ratio >= 0.45f) return NVSDK_NGX_PerfQuality_Value_MaxPerf;
    return NVSDK_NGX_PerfQuality_Value_UltraPerformance;
}

void apply_preset_hints(NVSDK_NGX_Parameter* params, std::uint32_t ngx_preset) noexcept {
    if (!params) return;
    params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_DLAA, ngx_preset);
    params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Quality, ngx_preset);
    params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Balanced, ngx_preset);
    params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_Performance, ngx_preset);
    params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraPerformance, ngx_preset);
    params->Set(NVSDK_NGX_Parameter_DLSS_Hint_Render_Preset_UltraQuality, ngx_preset);
}

// ---- Read-only NVAPI DRS DLSS SR preset override detector -------------------

bool detect_driver_dlss_sr_override_once() noexcept {
    // Minimal read-only NVAPI DRS query matching src/common/dlssg_profile.cpp.
    // Checks NGX_DLSS_SR_OVERRIDE (0x10E41E01) and
    // NGX_DLSS_SR_OVERRIDE_RENDER_PRESET_SELECTION (0x10E41DF3).
    constexpr std::uint32_t kSrOverride = 0x10E41E01u;
    constexpr std::uint32_t kSrPresetOverride = 0x10E41DF3u;
    constexpr std::size_t kStrLen = 2048;
    struct Setting {
        std::uint32_t version;
        wchar_t name[kStrLen];
        std::uint32_t id, type, location, predefined, valid;
        union { std::uint32_t dword; unsigned char storage[4100]; } def_val, cur_val;
    };
    struct Application {
        std::uint32_t version, predefined;
        wchar_t name[kStrLen], friendly[kStrLen], launcher[kStrLen];
    };
    static_assert(sizeof(Setting) == 12320 && sizeof(Application) == 12296);

    HMODULE nvapi = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!nvapi) return false;
    using QueryFn = void*(__cdecl*)(std::uint32_t);
    auto query = reinterpret_cast<QueryFn>(GetProcAddress(nvapi, "nvapi_QueryInterface"));
    if (!query) { FreeLibrary(nvapi); return false; }

    auto init = reinterpret_cast<int(__cdecl*)()>(query(0x0150E828u));
    auto unload = reinterpret_cast<int(__cdecl*)()>(query(0xD22BDD7Eu));
    auto create_sess = reinterpret_cast<int(__cdecl*)(void**)>(query(0x0694D52Eu));
    auto destroy_sess = reinterpret_cast<int(__cdecl*)(void*)>(query(0xDAD9CFF8u));
    auto load_sess = reinterpret_cast<int(__cdecl*)(void*)>(query(0x375DBD6Bu));
    auto get_base = reinterpret_cast<int(__cdecl*)(void*, void**)>(query(0xDA8466A0u));
    auto find_app = reinterpret_cast<int(__cdecl*)(void*, const wchar_t*, void**, Application*)>(query(0xEEE566B2u));
    auto get_set = reinterpret_cast<int(__cdecl*)(void*, void*, std::uint32_t, Setting*)>(query(0x73BF8338u));

    bool detected = false;
    if (init && unload && create_sess && destroy_sess && load_sess && get_set && init() == 0) {
        void* session = nullptr;
        if (create_sess(&session) == 0 && session) {
            if (load_sess(session) == 0) {
                auto check_profile = [&](void* profile) {
                    if (!profile) return;
                    auto check_key = [&](std::uint32_t key) -> std::uint32_t {
                        auto s = std::make_unique<Setting>();
                        s->version = static_cast<std::uint32_t>(sizeof(Setting)) | (1u << 16);
                        if (get_set(session, profile, key, s.get()) == 0 && s->type == 0) {
                            return s->cur_val.dword;
                        }
                        return 0u;
                    };
                    if (check_key(kSrOverride) != 0u || check_key(kSrPresetOverride) != 0u) {
                        detected = true;
                    }
                };
                if (get_base) {
                    void* base_profile = nullptr;
                    if (get_base(session, &base_profile) == 0) check_profile(base_profile);
                }
                if (!detected && find_app) {
                    wchar_t exe[MAX_PATH]{};
                    if (GetModuleFileNameW(nullptr, exe, MAX_PATH) > 0) {
                        const wchar_t* name = wcsrchr(exe, L'\\');
                        name = name ? name + 1 : exe;
                        void* app_profile = nullptr;
                        auto app = std::make_unique<Application>();
                        app->version = static_cast<std::uint32_t>(sizeof(Application)) | (1u << 16);
                        if (find_app(session, name, &app_profile, app.get()) == 0) {
                            check_profile(app_profile);
                        }
                    }
                }
            }
            destroy_sess(session);
        }
        unload();
    }
    FreeLibrary(nvapi);
    return detected;
}

// ---- Tracked scratch texture ------------------------------------------------

struct TrackedTex {
    ComPtr<ID3D12Resource> resource;
    DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
    std::uint32_t width{};
    std::uint32_t height{};
    D3D12_RESOURCE_STATES state{D3D12_RESOURCE_STATE_COMMON};

    bool matches(std::uint32_t w, std::uint32_t h, DXGI_FORMAT fmt) const noexcept {
        return resource && width == w && height == h && format == fmt;
    }

    HRESULT ensure(
        ID3D12Device* device,
        std::uint32_t w,
        std::uint32_t h,
        DXGI_FORMAT fmt,
        std::vector<ComPtr<ID3D12Resource>>& retire_bag) noexcept {
        if (matches(w, h, fmt)) return S_OK;
        if (resource) retire_bag.push_back(std::move(resource));
        width = 0; height = 0; format = DXGI_FORMAT_UNKNOWN; state = D3D12_RESOURCE_STATE_COMMON;

        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = w;
        desc.Height = h;
        desc.DepthOrArraySize = 1;
        desc.MipLevels = 1;
        desc.Format = fmt;
        desc.SampleDesc.Count = 1;
        desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

        const HRESULT hr = device->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
            IID_PPV_ARGS(&resource));
        if (SUCCEEDED(hr)) {
            width = w; height = h; format = fmt;
            state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
        return hr;
    }

    void transition(ID3D12GraphicsCommandList* list, D3D12_RESOURCE_STATES target) noexcept {
        if (!resource) return;
        if (state == target) {
            if (target == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                D3D12_RESOURCE_BARRIER uav{};
                uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
                uav.UAV.pResource = resource.Get();
                list->ResourceBarrier(1, &uav);
            }
            return;
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = resource.Get();
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = state;
        b.Transition.StateAfter = target;
        list->ResourceBarrier(1, &b);
        state = target;
    }

    void retire_into(std::vector<ComPtr<ID3D12Resource>>& bag) noexcept {
        if (resource) bag.push_back(std::move(resource));
        width = 0; height = 0; format = DXGI_FORMAT_UNKNOWN; state = D3D12_RESOURCE_STATE_COMMON;
    }
};

// ---- Private DLSS Sub-Feature (center or periphery) -------------------------

struct RetiredItem {
    std::uint64_t retire_after_eval{};
    ULONGLONG retire_after_ms{};
    NVSDK_NGX_Handle* ngx_handle{};
    D3D12NgxDispatch::ReleaseFn release_fn{};
    NVSDK_NGX_Parameter* ngx_params{};
    std::vector<ComPtr<ID3D12Resource>> resources;
};

[[nodiscard]] DXGI_FORMAT choose_color_scratch_format(DXGI_FORMAT src_fmt) noexcept {
    switch (src_fmt) {
    case DXGI_FORMAT_R11G11B10_FLOAT:
        return DXGI_FORMAT_R11G11B10_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_UNORM:
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    default:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    }
}

struct SubFeature {
    NVSDK_NGX_Handle* handle{};
    D3D12NgxDispatch::ReleaseFn release_fn{};
    NVSDK_NGX_Parameter* params{};

    std::uint32_t created_in_w{};
    std::uint32_t created_in_h{};
    std::uint32_t created_out_w{};
    std::uint32_t created_out_h{};
    int created_flags{};
    int created_perf_quality{};
    std::uint32_t created_preset{};
    bool created_is_rr{};
    bool needs_reset{true};

    TrackedTex scratch_color;
    TrackedTex scratch_depth;
    TrackedTex scratch_mv;
    TrackedTex scratch_bias;
    TrackedTex scratch_output;
    std::array<TrackedTex, common::kRrAuxCount> scratch_rr_aux;
    float cropped_view_to_clip[16]{};

    bool matches_contract(
        std::uint32_t in_w, std::uint32_t in_h,
        std::uint32_t out_w, std::uint32_t out_h,
        int flags, int perf_quality, std::uint32_t preset, bool is_rr) const noexcept {
        // Allow DRS render dims <= created_in dims without recreating the feature.
        return handle && params &&
               in_w <= created_in_w && in_h <= created_in_h &&
               in_w >= (created_in_w / 2u) && in_h >= (created_in_h / 2u) &&
               out_w == created_out_w && out_h == created_out_h &&
               flags == created_flags && perf_quality == created_perf_quality &&
               preset == created_preset && created_is_rr == is_rr;
    }

    void retire(std::deque<RetiredItem>& queue, std::uint64_t eval_index) noexcept {
        RetiredItem item{};
        item.retire_after_eval = eval_index + kRetireDelayEvals;
        item.retire_after_ms = GetTickCount64() + 500u;
        item.ngx_handle = handle;
        item.release_fn = release_fn;
        item.ngx_params = params;
        scratch_color.retire_into(item.resources);
        scratch_depth.retire_into(item.resources);
        scratch_mv.retire_into(item.resources);
        scratch_bias.retire_into(item.resources);
        scratch_output.retire_into(item.resources);
        for (auto& aux : scratch_rr_aux) aux.retire_into(item.resources);
        handle = nullptr;
        release_fn = nullptr;
        params = nullptr;
        created_in_w = created_in_h = created_out_w = created_out_h = 0;
        created_is_rr = false;
        needs_reset = true;
        if (item.ngx_handle || item.ngx_params || !item.resources.empty()) {
            queue.push_back(std::move(item));
        }
    }
};

struct EyeLane {
    SubFeature center;
    SubFeature periph;
    // Active debounced geometry parameters (prevents VRAM thrash while dragging sliders).
    bool has_committed{};
    float committed_width{0.45f};
    float committed_height{0.45f};
    float committed_guard{0.06f};
    int committed_center_preset{4};
    int committed_periph_preset{2};
    int committed_periph_scale{50};
    ULONGLONG pending_change_since{};
    bool change_pending{};
    // Phase 2 dynamic eye-tracking state (indexed per physical eye so shared
    // single-handle AFR lanes keep independent Left/Right gaze smoothing) &
    // previous crop origin for MV delta compensation.
    std::array<GazeFilterState, 2> gaze_filter{};
    bool has_prev_crop{};
    int prev_eye_idx{-1};
    std::uint32_t prev_center_rx{};
    std::uint32_t prev_center_ry{};
    std::uint32_t prev_center_mv_ox{};
    std::uint32_t prev_center_mv_oy{};
};

struct DeviceContext {
    ComPtr<ID3D12Device> device;
    FoveatedPipelines pipelines;
    ComPtr<ID3D12DescriptorHeap> srv_uav_heap;
    UINT descriptor_inc{};
    UINT next_slice{};

    // Non-blocking GPU timestamp ring for real DLSS ms & gain measurement.
    static constexpr UINT kTimingSlots = 32;
    static constexpr std::uint64_t kHarvestLag = 6;
    struct TimingSlot {
        bool occupied{};
        bool is_baseline{};
        std::uint32_t render_w_q{};
        std::uint32_t render_h_q{};
        std::uint32_t out_w{};
        std::uint32_t out_h{};
        std::uint64_t write_seq{};
    };
    ComPtr<ID3D12QueryHeap> query_heap;
    ComPtr<ID3D12Resource> query_readback;
    const std::uint64_t* mapped_timestamps{};
    std::uint64_t gpu_timestamp_freq{};
    std::array<TimingSlot, kTimingSlots> timing_slots{};
    UINT next_timing_slot{};
    std::uint64_t timing_seq{};

    bool init(ID3D12Device* dev) noexcept {
        if (!dev) return false;
        if (device.Get() == dev && pipelines.valid() && srv_uav_heap) return true;
        reset_timing();
        device = dev;
        if (FAILED(create_foveated_pipelines(dev, pipelines))) return false;
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.NumDescriptors = kTotalDescriptors;
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&srv_uav_heap)))) return false;
        descriptor_inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        next_slice = 0;
        init_timing(dev);
        return true;
    }

    void reset_timing() noexcept {
        if (query_readback && mapped_timestamps) {
            D3D12_RANGE written{0, 0};
            query_readback->Unmap(0, &written);
            mapped_timestamps = nullptr;
        }
        query_readback.Reset();
        query_heap.Reset();
        gpu_timestamp_freq = 0;
        timing_slots = {};
        next_timing_slot = 0;
        timing_seq = 0;
    }

    void init_timing(ID3D12Device* dev) noexcept {
        if (!dev) return;
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ComPtr<ID3D12CommandQueue> probe_queue;
        UINT64 freq = 0;
        if (FAILED(dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&probe_queue))) ||
            !probe_queue || FAILED(probe_queue->GetTimestampFrequency(&freq)) || freq == 0) {
            return;
        }
        D3D12_QUERY_HEAP_DESC qhd{};
        qhd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        qhd.Count = kTimingSlots * 2u;
        if (FAILED(dev->CreateQueryHeap(&qhd, IID_PPV_ARGS(&query_heap)))) return;

        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = sizeof(std::uint64_t) * kTimingSlots * 2u;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_UNKNOWN;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &rd,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                IID_PPV_ARGS(&query_readback)))) {
            query_heap.Reset();
            return;
        }
        void* mapped = nullptr;
        D3D12_RANGE read_all{0, static_cast<SIZE_T>(rd.Width)};
        if (FAILED(query_readback->Map(0, &read_all, &mapped)) || !mapped) {
            query_readback.Reset();
            query_heap.Reset();
            return;
        }
        mapped_timestamps = static_cast<const std::uint64_t*>(mapped);
        gpu_timestamp_freq = freq;
    }

    bool timing_ready() const noexcept {
        return query_heap && query_readback && mapped_timestamps && gpu_timestamp_freq > 0;
    }

    int begin_timing(
        ID3D12GraphicsCommandList* list,
        bool is_baseline,
        std::uint32_t render_w_q,
        std::uint32_t render_h_q,
        std::uint32_t out_w,
        std::uint32_t out_h) noexcept {
        if (!list || !timing_ready()) return -1;
        const UINT slot = next_timing_slot;
        next_timing_slot = (next_timing_slot + 1u) % kTimingSlots;
        ++timing_seq;
        timing_slots[slot] = TimingSlot{true, is_baseline, render_w_q, render_h_q, out_w, out_h, timing_seq};
        list->EndQuery(query_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2u);
        return static_cast<int>(slot);
    }

    void end_timing(ID3D12GraphicsCommandList* list, int token) noexcept {
        if (!list || !timing_ready() || token < 0 || token >= static_cast<int>(kTimingSlots)) return;
        const UINT slot = static_cast<UINT>(token);
        list->EndQuery(query_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2u + 1u);
        list->ResolveQueryData(
            query_heap.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
            slot * 2u, 2u,
            query_readback.Get(), static_cast<UINT64>(slot * 2u) * sizeof(std::uint64_t));
    }

    template <class Callback>
    void harvest_timings(Callback&& on_sample) noexcept {
        if (!timing_ready()) return;
        for (UINT i = 0; i < kTimingSlots; ++i) {
            auto& slot = timing_slots[i];
            if (!slot.occupied) continue;
            if (slot.write_seq + kHarvestLag > timing_seq) continue;
            const std::uint64_t t0 = mapped_timestamps[i * 2u];
            const std::uint64_t t1 = mapped_timestamps[i * 2u + 1u];
            slot.occupied = false;
            if (t1 > t0) {
                const double ms = static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(gpu_timestamp_freq);
                if (ms >= 0.02 && ms <= 60.0) {
                    on_sample(slot.is_baseline, slot.render_w_q, slot.render_h_q, slot.out_w, slot.out_h, static_cast<float>(ms));
                }
            }
        }
    }

    UINT allocate_slice() noexcept {
        const UINT slice = next_slice;
        next_slice = (next_slice + 1u) % kHeapSlices;
        return slice;
    }

    D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle(UINT slice, UINT slot) const noexcept {
        auto h = srv_uav_heap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<SIZE_T>(slice * kDescriptorsPerSlice + slot) * descriptor_inc;
        return h;
    }

    D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle(UINT slice, UINT slot) const noexcept {
        auto h = srv_uav_heap->GetGPUDescriptorHandleForHeapStart();
        h.ptr += static_cast<UINT64>(slice * kDescriptorsPerSlice + slot) * descriptor_inc;
        return h;
    }
};

struct EngineState {
    std::mutex mutex;
    RuntimeConfig config{};
    NgxParamApi ngx_params;
    DeviceContext dev_ctx;

    std::unordered_map<std::uint32_t, SourceFeatureInfo> source_features;
    std::unordered_map<std::uint32_t, common::HandleEyeBinding> handle_eye_assignment;
    int next_auto_eye{0};
    std::uint32_t last_eye_assign_out_w{};
    std::uint32_t last_eye_assign_out_h{};
    bool sbs_input_atlas_seen{};

    std::unordered_map<std::uint64_t, EyeLane> lanes;
    std::deque<RetiredItem> retired;
    std::uint64_t eval_counter{};

    // Telemetry
    bool active{};
    bool fallback{};
    bool driver_override_checked{};
    bool driver_override{};
    bool eye_tracking_active{};
    float gaze_u{0.5f};
    float gaze_v{0.5f};
    std::uint32_t eye_width{};
    std::uint32_t eye_height{};
    std::uint32_t center_w_px{};
    std::uint32_t center_h_px{};
    std::uint32_t periph_w_px{};
    std::uint32_t periph_h_px{};
    std::uint64_t foveated_evals{};
    ULONGLONG last_active_ms{};
    // GPU timestamp metrics (matched by DLSS render + output resolution).
    // Uses P25 lower-quartile windows so async-queue GPU preemption spikes (e.g.
    // Hybrid / OSR / AER 4X synthesis on a separate queue) do not inflate times.
    static constexpr std::size_t kBaselineWindow = 16;
    static constexpr std::size_t kFoveatedWindow = 48;
    static constexpr std::size_t kIntervalWindow = 32;
    std::uint32_t timed_render_w_q{};
    std::uint32_t timed_render_h_q{};
    std::uint32_t timed_out_w{};
    std::uint32_t timed_out_h{};
    std::uint32_t baseline_queued{};
    std::uint32_t baseline_calibrate_attempts{};
    std::uint32_t baseline_off_counter{};
    std::array<float, kBaselineWindow> baseline_ring{};
    std::size_t baseline_ring_head{};
    std::size_t baseline_ring_count{};
    std::array<float, kFoveatedWindow> foveated_ring{};
    std::size_t foveated_ring_head{};
    std::size_t foveated_ring_count{};
    std::array<float, kIntervalWindow> interval_ring{};
    std::size_t interval_ring_head{};
    std::size_t interval_ring_count{};
    LARGE_INTEGER qpc_freq{};
    LARGE_INTEGER last_eval_qpc{};
    bool has_last_eval_qpc{};
    bool baseline_valid{};
    bool foveated_timing_valid{};
    float baseline_ms{};
    float foveated_ms{};
    float dlss_eval_interval_ms{};
    std::uint32_t passes_per_frame{1u};
    std::uint64_t last_xr_diag_sig{};
    std::uint32_t xr_diag_logged{};
    bool timing_logged_once{};
    std::string message;
    FILE* log_file{};
};

EngineState& engine() {
    static auto* s = new EngineState();
    return *s;
}

void diag_log(EngineState& s, const char* msg, std::uint64_t a = 0, std::uint64_t b = 0, std::uint64_t c = 0) noexcept {
    if (!s.config.diagnostics) return;
    if (!s.log_file) {
        HMODULE mod = nullptr;
        if (!GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&engine), &mod) || !mod) {
            return;
        }
        wchar_t dir[MAX_PATH]{};
        if (GetModuleFileNameW(mod, dir, MAX_PATH) == 0) return;
        wchar_t* slash = wcsrchr(dir, L'\\');
        if (!slash) return;
        *slash = L'\0';
        wchar_t path[MAX_PATH]{};
        swprintf_s(path, L"%s\\ofxr-foveated-pid%lu.log", dir, GetCurrentProcessId());
        s.log_file = _wfsopen(path, L"wb", _SH_DENYWR);
    }
    if (s.log_file) {
        std::fprintf(s.log_file, "%llu %s a=%llu b=%llu c=%llu\n",
            static_cast<unsigned long long>(GetTickCount64()), msg,
            static_cast<unsigned long long>(a),
            static_cast<unsigned long long>(b),
            static_cast<unsigned long long>(c));
        std::fflush(s.log_file);
    }
}

void drain_retired(EngineState& s, bool force = false) noexcept {
    const ULONGLONG now_ms = GetTickCount64();
    while (!s.retired.empty()) {
        const auto& front = s.retired.front();
        const bool eval_ready = front.retire_after_eval <= s.eval_counter;
        const bool time_ready = front.retire_after_ms != 0 && now_ms >= front.retire_after_ms;
        if (!force && !eval_ready && !time_ready) break;
        auto item = std::move(s.retired.front());
        s.retired.pop_front();
        if (item.ngx_handle && item.release_fn) {
            static_cast<void>(item.release_fn(item.ngx_handle));
        }
        if (item.ngx_params) {
            s.ngx_params.release(item.ngx_params);
        }
        item.resources.clear();
    }
}

void create_null_srv(ID3D12Device* dev, D3D12_CPU_DESCRIPTOR_HANDLE dst, DXGI_FORMAT fmt) noexcept {
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = fmt;
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Texture2D.MipLevels = 1;
    dev->CreateShaderResourceView(nullptr, &d, dst);
}

void create_null_uav(ID3D12Device* dev, D3D12_CPU_DESCRIPTOR_HANDLE dst, DXGI_FORMAT fmt) noexcept {
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
    d.Format = fmt;
    d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    dev->CreateUnorderedAccessView(nullptr, nullptr, &d, dst);
}

void create_tex_srv(ID3D12Device* dev, ID3D12Resource* res, DXGI_FORMAT fmt, D3D12_CPU_DESCRIPTOR_HANDLE dst) noexcept {
    if (!res || fmt == DXGI_FORMAT_UNKNOWN) {
        create_null_srv(dev, dst, fmt != DXGI_FORMAT_UNKNOWN ? fmt : DXGI_FORMAT_R8_UNORM);
        return;
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = fmt;
    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    d.Texture2D.MipLevels = 1;
    d.Texture2D.MostDetailedMip = 0;
    dev->CreateShaderResourceView(res, &d, dst);
}

void create_tex_uav(ID3D12Device* dev, ID3D12Resource* res, DXGI_FORMAT fmt, D3D12_CPU_DESCRIPTOR_HANDLE dst) noexcept {
    if (!res || fmt == DXGI_FORMAT_UNKNOWN) {
        create_null_uav(dev, dst, fmt != DXGI_FORMAT_UNKNOWN ? fmt : DXGI_FORMAT_R8_UNORM);
        return;
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
    d.Format = fmt;
    d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    d.Texture2D.MipSlice = 0;
    dev->CreateUnorderedAccessView(res, nullptr, &d, dst);
}

bool ensure_subfeature(
    EngineState& s,
    SubFeature& sub,
    ID3D12Device* dev,
    ID3D12GraphicsCommandList* list,
    const D3D12NgxDispatch& ngx,
    std::uint32_t in_w,
    std::uint32_t in_h,
    std::uint32_t out_w,
    std::uint32_t out_h,
    int flags,
    int perf_quality,
    std::uint32_t ngx_preset,
    std::uint32_t creation_node_mask,
    std::uint32_t visibility_node_mask,
    DXGI_FORMAT color_scratch_fmt,
    DXGI_FORMAT output_scratch_fmt,
    DXGI_FORMAT mv_scratch_fmt,
    bool need_input_scratch,
    bool need_bias_scratch,
    bool mv_low_res,
    const SourceFeatureInfo& meta,
    bool* out_created = nullptr) noexcept {
    if (out_created) *out_created = false;
    if (!sub.matches_contract(in_w, in_h, out_w, out_h, flags, perf_quality, ngx_preset, meta.is_ray_reconstruction)) {
        if (out_created) *out_created = true;
        sub.retire(s.retired, s.eval_counter);

        NVSDK_NGX_Parameter* params = s.ngx_params.allocate();
        if (!params) return false;

        params->Set(NVSDK_NGX_Parameter_CreationNodeMask, creation_node_mask ? creation_node_mask : 1u);
        params->Set(NVSDK_NGX_Parameter_VisibilityNodeMask, visibility_node_mask ? visibility_node_mask : 1u);
        params->Set(NVSDK_NGX_Parameter_Width, in_w);
        params->Set(NVSDK_NGX_Parameter_Height, in_h);
        params->Set(NVSDK_NGX_Parameter_OutWidth, out_w);
        params->Set(NVSDK_NGX_Parameter_OutHeight, out_h);
        params->Set(NVSDK_NGX_Parameter_PerfQualityValue, perf_quality);
        params->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, flags);
        params->Set(NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, 0);
        if (meta.is_ray_reconstruction) {
            common::copy_rr_create_params(params, meta);
            common::apply_rr_preset_hints(params, ngx_preset);
        } else {
            apply_preset_hints(params, ngx_preset);
        }

        NVSDK_NGX_Handle* created = nullptr;
        const int feat_type = meta.is_ray_reconstruction
            ? static_cast<int>(NVSDK_NGX_Feature_RayReconstruction)
            : static_cast<int>(NVSDK_NGX_Feature_SuperSampling);
        const int res = ngx.create(list, feat_type, params, &created);
        if (NVSDK_NGX_FAILED(res) || !created) {
            diag_log(s, "subfeature_create_failed", static_cast<std::uint32_t>(res),
                (std::uint64_t(in_w) << 32) | in_h, (std::uint64_t(out_w) << 32) | out_h);
            s.ngx_params.release(params);
            return false;
        }
        sub.handle = created;
        sub.release_fn = ngx.release;
        sub.params = params;
        sub.created_in_w = in_w;
        sub.created_in_h = in_h;
        sub.created_out_w = out_w;
        sub.created_out_h = out_h;
        sub.created_flags = flags;
        sub.created_perf_quality = perf_quality;
        sub.created_preset = ngx_preset;
        sub.created_is_rr = meta.is_ray_reconstruction;
        sub.needs_reset = true;
        diag_log(s, "subfeature_created", ngx_preset,
            (std::uint64_t(in_w) << 32) | in_h, (std::uint64_t(out_w) << 32) | out_h);
    }

    std::vector<ComPtr<ID3D12Resource>> retire_bag;
    if (FAILED(sub.scratch_output.ensure(dev, out_w, out_h, output_scratch_fmt, retire_bag))) {
        return false;
    }
    if (need_input_scratch) {
        const std::uint32_t mv_w = mv_low_res ? in_w : out_w;
        const std::uint32_t mv_h = mv_low_res ? in_h : out_h;
        if (FAILED(sub.scratch_color.ensure(dev, in_w, in_h, color_scratch_fmt, retire_bag)) ||
            FAILED(sub.scratch_depth.ensure(dev, in_w, in_h, DXGI_FORMAT_R32_FLOAT, retire_bag)) ||
            FAILED(sub.scratch_mv.ensure(dev, mv_w, mv_h, mv_scratch_fmt, retire_bag))) {
            return false;
        }
        if (need_bias_scratch) {
            if (FAILED(sub.scratch_bias.ensure(dev, in_w, in_h, DXGI_FORMAT_R8_UNORM, retire_bag))) {
                return false;
            }
        }
    }
    if (!retire_bag.empty()) {
        RetiredItem item{};
        item.retire_after_eval = s.eval_counter + kRetireDelayEvals;
        item.retire_after_ms = GetTickCount64() + 500u;
        item.resources = std::move(retire_bag);
        s.retired.push_back(std::move(item));
    }
    return true;
}

void copy_eval_scalars(
    NVSDK_NGX_Parameter* dst,
    const NVSDK_NGX_Parameter* src,
    float mv_scale_mult_x,
    float mv_scale_mult_y,
    float jitter_mult_x,
    float jitter_mult_y,
    bool force_reset) noexcept {
    const float jx = get_or<float>(src, NVSDK_NGX_Parameter_Jitter_Offset_X, 0.0f) * jitter_mult_x;
    const float jy = get_or<float>(src, NVSDK_NGX_Parameter_Jitter_Offset_Y, 0.0f) * jitter_mult_y;
    const float mx = get_or<float>(src, NVSDK_NGX_Parameter_MV_Scale_X, 1.0f) * mv_scale_mult_x;
    const float my = get_or<float>(src, NVSDK_NGX_Parameter_MV_Scale_Y, 1.0f) * mv_scale_mult_y;
    const int reset = force_reset ? 1 : get_or<int>(src, NVSDK_NGX_Parameter_Reset, 0);

    dst->Set(NVSDK_NGX_Parameter_Jitter_Offset_X, jx);
    dst->Set(NVSDK_NGX_Parameter_Jitter_Offset_Y, jy);
    dst->Set(NVSDK_NGX_Parameter_MV_Scale_X, mx);
    dst->Set(NVSDK_NGX_Parameter_MV_Scale_Y, my);
    dst->Set(NVSDK_NGX_Parameter_Reset, reset);

    float fval{};
    if (try_get(src, NVSDK_NGX_Parameter_Sharpness, fval))
        dst->Set(NVSDK_NGX_Parameter_Sharpness, fval);
    if (try_get(src, NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, fval))
        dst->Set(NVSDK_NGX_Parameter_FrameTimeDeltaInMsec, fval);
    if (try_get(src, NVSDK_NGX_Parameter_DLSS_Pre_Exposure, fval))
        dst->Set(NVSDK_NGX_Parameter_DLSS_Pre_Exposure, fval);
    if (try_get(src, NVSDK_NGX_Parameter_DLSS_Exposure_Scale, fval))
        dst->Set(NVSDK_NGX_Parameter_DLSS_Exposure_Scale, fval);

    int ival{};
    if (try_get(src, NVSDK_NGX_Parameter_TonemapperType, ival))
        dst->Set(NVSDK_NGX_Parameter_TonemapperType, ival);
    if (try_get(src, NVSDK_NGX_Parameter_DLSS_Indicator_Invert_X_Axis, ival))
        dst->Set(NVSDK_NGX_Parameter_DLSS_Indicator_Invert_X_Axis, ival);
    if (try_get(src, NVSDK_NGX_Parameter_DLSS_Indicator_Invert_Y_Axis, ival))
        dst->Set(NVSDK_NGX_Parameter_DLSS_Indicator_Invert_Y_Axis, ival);

    ID3D12Resource* exposure = get_or<ID3D12Resource*>(src, NVSDK_NGX_Parameter_ExposureTexture, nullptr);
    dst->Set(NVSDK_NGX_Parameter_ExposureTexture, exposure);
}

void set_zero_subrects(
    NVSDK_NGX_Parameter* dst,
    std::uint32_t render_w,
    std::uint32_t render_h) noexcept {
    dst->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, 0u);
    dst->Set(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, 0u);
    dst->Set(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, 0u);
    dst->Set(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, 0u);
    dst->Set(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, 0u);
    dst->Set(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y, 0u);
    dst->Set(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_X, 0u);
    dst->Set(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_Y, 0u);
    dst->Set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X, 0u);
    dst->Set(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y, 0u);
    dst->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, render_w);
    dst->Set(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, render_h);
}

void set_fallback_status(EngineState& s, const char* reason) noexcept {
    const std::string next_msg = reason ? reason : "Fallback to original DLSS";
    const bool changed = !s.fallback || s.message != next_msg;
    s.fallback = true;
    s.active = false;
    s.message = next_msg;
    if (changed) {
        diag_log(s, "fallback", s.eval_counter);
    }
}

void record_dlss_eval_interval(EngineState& s) noexcept {
    if (s.qpc_freq.QuadPart == 0) {
        QueryPerformanceFrequency(&s.qpc_freq);
        if (s.qpc_freq.QuadPart <= 0) return;
    }
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    if (!s.has_last_eval_qpc) {
        s.last_eval_qpc = now;
        s.has_last_eval_qpc = true;
        return;
    }
    const double dt_ms = static_cast<double>(now.QuadPart - s.last_eval_qpc.QuadPart) * 1000.0 /
                         static_cast<double>(s.qpc_freq.QuadPart);
    // Ignore same-frame calibration handoff (< 0.25 ms) so evaluate + baseline_begin don't double-count.
    if (dt_ms < 0.25) return;
    s.last_eval_qpc = now;
    if (dt_ms <= 250.0) {
        s.interval_ring[s.interval_ring_head] = static_cast<float>(dt_ms);
        s.interval_ring_head = (s.interval_ring_head + 1u) % EngineState::kIntervalWindow;
        if (s.interval_ring_count < EngineState::kIntervalWindow) ++s.interval_ring_count;
        if (s.interval_ring_count >= 4u) {
            s.dlss_eval_interval_ms = trimmed_mean_interval(s.interval_ring.data(), s.interval_ring_count);
        }
    }
}

void reset_foveated_timing_samples(EngineState& s) noexcept {
    s.foveated_ring_head = 0;
    s.foveated_ring_count = 0;
    s.foveated_timing_valid = false;
    s.foveated_ms = 0.0f;
    s.timing_logged_once = false;
}

void harvest_engine_timings(EngineState& s) noexcept {
    s.dev_ctx.harvest_timings([&](bool is_baseline,
        std::uint32_t rw_q, std::uint32_t rh_q, std::uint32_t w, std::uint32_t h, float ms) {
        if (rw_q != s.timed_render_w_q || rh_q != s.timed_render_h_q ||
            w != s.timed_out_w || h != s.timed_out_h) return;
        if (is_baseline) {
            s.baseline_ring[s.baseline_ring_head] = ms;
            s.baseline_ring_head = (s.baseline_ring_head + 1u) % EngineState::kBaselineWindow;
            if (s.baseline_ring_count < EngineState::kBaselineWindow) ++s.baseline_ring_count;
            s.baseline_ms = percentile_value(s.baseline_ring.data(), s.baseline_ring_count, 0.25f);
            if (s.baseline_ring_count >= 4u) s.baseline_valid = true;
        } else {
            s.foveated_ring[s.foveated_ring_head] = ms;
            s.foveated_ring_head = (s.foveated_ring_head + 1u) % EngineState::kFoveatedWindow;
            if (s.foveated_ring_count < EngineState::kFoveatedWindow) ++s.foveated_ring_count;
            s.foveated_ms = percentile_value(s.foveated_ring.data(), s.foveated_ring_count, 0.25f);
            if (s.foveated_ring_count >= 4u) s.foveated_timing_valid = true;
        }
    });
}

void ensure_timing_resolution(
    EngineState& s,
    std::uint32_t render_w,
    std::uint32_t render_h,
    std::uint32_t out_w,
    std::uint32_t out_h) noexcept {
    const std::uint32_t rw_q = render_w & ~15u;
    const std::uint32_t rh_q = render_h & ~15u;
    if (s.timed_render_w_q == rw_q && s.timed_render_h_q == rh_q &&
        s.timed_out_w == out_w && s.timed_out_h == out_h) return;
    s.timed_render_w_q = rw_q;
    s.timed_render_h_q = rh_q;
    s.timed_out_w = out_w;
    s.timed_out_h = out_h;
    s.baseline_queued = 0;
    s.baseline_calibrate_attempts = 0;
    s.baseline_ring_head = 0;
    s.baseline_ring_count = 0;
    s.baseline_valid = false;
    s.baseline_ms = 0.0f;
    reset_foveated_timing_samples(s);
}

} // namespace

void d3d12_configure(const RuntimeConfig* config) noexcept {
    if (!config || config->size < sizeof(RuntimeConfig)) return;
    auto& s = engine();
    std::scoped_lock lock(s.mutex);
    const bool was_enabled = s.config.enabled;
    const bool swap_changed = s.config.swap_eyes != config->swap_eyes;
    s.config = *config;
    if (swap_changed) {
        for (auto& [k, lane] : s.lanes) {
            lane.gaze_filter = {};
            lane.has_prev_crop = false;
            lane.center.needs_reset = true;
            lane.periph.needs_reset = true;
        }
    }
    set_eye_tracking_requested(s.config.mode == 1);
    if (s.config.enabled && !s.driver_override_checked) {
        s.driver_override_checked = true;
        s.driver_override = detect_driver_dlss_sr_override_once();
    }
    if (!s.config.enabled && was_enabled) {
        // Disabling resets live activity cleanly; keep lanes retired gracefully.
        for (auto& [k, lane] : s.lanes) {
            lane.center.retire(s.retired, s.eval_counter);
            lane.periph.retire(s.retired, s.eval_counter);
        }
        s.lanes.clear();
        s.active = false;
        s.fallback = false;
        s.eye_tracking_active = false;
        s.message.clear();
    }
}

void d3d12_query_status(RuntimeTelemetry* out) noexcept {
    if (!out || out->size < sizeof(RuntimeTelemetry)) return;
    auto& s = engine();
    std::scoped_lock lock(s.mutex);
    if (!s.retired.empty()) drain_retired(s, false);
    const ULONGLONG now = GetTickCount64();
    const bool recent = s.active && s.last_active_ms && now >= s.last_active_ms && (now - s.last_active_ms) < 2000;
    out->active = recent;
    out->fallback = s.fallback;
    out->driver_override = s.driver_override;
    out->eye_tracking_active = recent && s.eye_tracking_active;
    out->gaze_u = s.gaze_u;
    out->gaze_v = s.gaze_v;
    out->eye_width = s.eye_width;
    out->eye_height = s.eye_height;
    out->center_width_px = s.center_w_px;
    out->center_height_px = s.center_h_px;
    out->periph_width_px = s.periph_w_px;
    out->periph_height_px = s.periph_h_px;
    out->evaluations = s.foveated_evals;
    out->baseline_valid = s.baseline_valid;
    out->gpu_timing_valid = s.baseline_valid && s.foveated_timing_valid && recent;
    out->dlss_baseline_ms = s.baseline_ms;
    out->dlss_foveated_ms = s.foveated_ms;
    out->passes_per_frame = s.passes_per_frame;
    out->dlss_eval_interval_ms = s.dlss_eval_interval_ms;
    std::snprintf(out->message, sizeof(out->message), "%s", s.message.c_str());
}

void d3d12_on_create(const SourceFeatureInfo* info) noexcept {
    if (!info || !info->handle_id) return;
    auto& s = engine();
    std::scoped_lock lock(s.mutex);
    s.source_features[info->handle_id] = *info;
}

void d3d12_on_release(std::uint32_t handle_id) noexcept {
    if (!handle_id) return;
    auto& s = engine();
    std::scoped_lock lock(s.mutex);
    s.source_features.erase(handle_id);
    s.handle_eye_assignment.erase(handle_id);
    for (int eye = 0; eye < 2; ++eye) {
        const std::uint64_t key = (static_cast<std::uint64_t>(handle_id) << 2) | static_cast<std::uint64_t>(eye);
        const auto it = s.lanes.find(key);
        if (it != s.lanes.end()) {
            it->second.center.retire(s.retired, s.eval_counter);
            it->second.periph.retire(s.retired, s.eval_counter);
            s.lanes.erase(it);
        }
    }
}

bool d3d12_evaluate(
    ID3D12GraphicsCommandList* list,
    const SourceFeatureInfo* info,
    const NVSDK_NGX_Parameter* caller_params,
    const D3D12NgxDispatch* ngx,
    int* out_ngx_result) noexcept {
    try {
        if (!list || !info || !caller_params || !ngx || !ngx->create || !ngx->evaluate || !ngx->release || !out_ngx_result) {
            return false;
        }
        auto& s = engine();
        std::scoped_lock lock(s.mutex);
        if (!s.retired.empty()) drain_retired(s, false);
        if (!s.config.enabled) return false;

        ++s.eval_counter;
        drain_retired(s, false);

        // Pull game resources from caller_params.
        ID3D12Resource* src_color = get_or<ID3D12Resource*>(caller_params, NVSDK_NGX_Parameter_Color, nullptr);
        ID3D12Resource* src_depth = get_or<ID3D12Resource*>(caller_params, NVSDK_NGX_Parameter_Depth, nullptr);
        ID3D12Resource* src_mv = get_or<ID3D12Resource*>(caller_params, NVSDK_NGX_Parameter_MotionVectors, nullptr);
        ID3D12Resource* dst_output = get_or<ID3D12Resource*>(caller_params, NVSDK_NGX_Parameter_Output, nullptr);
        ID3D12Resource* src_bias = get_or<ID3D12Resource*>(caller_params, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask, nullptr);

        if (!src_color || !src_depth || !src_mv || !dst_output) {
            set_fallback_status(s, "Fallback: missing DLSS input or output resource");
            return false;
        }

        const auto c_desc = src_color->GetDesc();
        const auto d_desc = src_depth->GetDesc();
        const auto m_desc = src_mv->GetDesc();
        const auto o_desc = dst_output->GetDesc();

        if (c_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            d_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            m_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            o_desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            c_desc.DepthOrArraySize != 1 || o_desc.DepthOrArraySize != 1 ||
            c_desc.SampleDesc.Count != 1 || o_desc.SampleDesc.Count != 1) {
            set_fallback_status(s, "Fallback: unsupported array or MSAA DLSS texture");
            return false;
        }
        if ((o_desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) == 0) {
            set_fallback_status(s, "Fallback: DLSS output texture lacks UAV flag");
            return false;
        }

        // Resolve device and ensure pipelines + descriptor heap.
        ComPtr<ID3D12Device> dev_out, dev_list;
        if (FAILED(dst_output->GetDevice(IID_PPV_ARGS(&dev_out))) ||
            FAILED(list->GetDevice(IID_PPV_ARGS(&dev_list))) ||
            !dev_out || !dev_list) {
            set_fallback_status(s, "Fallback: unable to query D3D12 device");
            return false;
        }
        if (!s.dev_ctx.init(dev_out.Get())) {
            set_fallback_status(s, "Fallback: failed to initialize foveated D3D12 shaders");
            return false;
        }

        // Merge known creation metadata with live info.
        SourceFeatureInfo meta = *info;
        if (const auto it = s.source_features.find(info->handle_id); it != s.source_features.end()) {
            if (!meta.flags_known && it->second.flags_known) {
                meta.create_flags = it->second.create_flags;
                meta.flags_known = true;
            }
            if (!meta.width) meta.width = it->second.width;
            if (!meta.height) meta.height = it->second.height;
            if (!meta.out_width) meta.out_width = it->second.out_width;
            if (!meta.out_height) meta.out_height = it->second.out_height;
            if (!meta.perf_quality_known && it->second.perf_quality_known) {
                meta.perf_quality = it->second.perf_quality;
                meta.perf_quality_known = true;
            }
            if (!meta.is_ray_reconstruction && it->second.is_ray_reconstruction) {
                meta.is_ray_reconstruction = true;
            }
            if (!meta.rr_params_known && it->second.rr_params_known) {
                meta.rr_denoise_mode = it->second.rr_denoise_mode;
                meta.rr_roughness_mode = it->second.rr_roughness_mode;
                meta.rr_use_hw_depth = it->second.rr_use_hw_depth;
                meta.rr_params_known = true;
            }
        }
        if (meta.is_ray_reconstruction &&
            get_or<ID3D12Resource*>(caller_params, NVSDK_NGX_Parameter_DLSSD_OutputAlpha, nullptr) != nullptr) {
            set_fallback_status(s, "Fallback: RR OutputAlpha pass not foveated");
            return false;
        }

        const bool hdr = meta.flags_known && (meta.create_flags & NVSDK_NGX_DLSS_Feature_Flags_IsHDR) != 0;
        const bool mv_low_res = !meta.flags_known || (meta.create_flags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) != 0;

        const DXGI_FORMAT c_srv_fmt = srv_format_for_color(c_desc.Format, hdr);
        const DXGI_FORMAT d_srv_fmt = srv_format_for_depth(d_desc.Format);
        const DXGI_FORMAT m_srv_fmt = srv_format_for_mv(m_desc.Format);
        const DXGI_FORMAT o_uav_fmt = uav_format_for_output(o_desc.Format, hdr);
        const DXGI_FORMAT b_srv_fmt = src_bias ? srv_format_for_bias(src_bias->GetDesc().Format) : DXGI_FORMAT_UNKNOWN;
        const bool use_bias = src_bias && b_srv_fmt != DXGI_FORMAT_UNKNOWN &&
                              src_bias->GetDesc().Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                              src_bias->GetDesc().DepthOrArraySize == 1;

        if (c_srv_fmt == DXGI_FORMAT_UNKNOWN || d_srv_fmt == DXGI_FORMAT_UNKNOWN ||
            m_srv_fmt == DXGI_FORMAT_UNKNOWN || o_uav_fmt == DXGI_FORMAT_UNKNOWN) {
            if (!s.fallback || s.message != "Fallback: unsupported DLSS input/output DXGI format") {
                diag_log(s, "unsupported_formats",
                    (static_cast<std::uint64_t>(c_desc.Format) << 32) | static_cast<std::uint64_t>(d_desc.Format),
                    (static_cast<std::uint64_t>(m_desc.Format) << 32) | static_cast<std::uint64_t>(o_desc.Format),
                    hdr ? 1u : 0u);
            }
            set_fallback_status(s, "Fallback: unsupported DLSS input/output DXGI format");
            return false;
        }
        const DXGI_FORMAT mv_scratch_fmt =
            (m_srv_fmt == DXGI_FORMAT_R32G32_FLOAT || m_srv_fmt == DXGI_FORMAT_R32G32B32A32_FLOAT ||
             m_srv_fmt == DXGI_FORMAT_R16G16_SNORM || m_srv_fmt == DXGI_FORMAT_R16G16_UNORM ||
             m_srv_fmt == DXGI_FORMAT_R16G16B16A16_SNORM || m_srv_fmt == DXGI_FORMAT_R16G16B16A16_UNORM)
                ? DXGI_FORMAT_R32G32_FLOAT
                : DXGI_FORMAT_R16G16_FLOAT;

        // Parse render & output subrects.
        const std::uint32_t c_sub_x = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X, 0u);
        const std::uint32_t c_sub_y = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y, 0u);
        const std::uint32_t d_sub_x = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X, 0u);
        const std::uint32_t d_sub_y = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y, 0u);
        const std::uint32_t m_sub_x = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X, 0u);
        const std::uint32_t m_sub_y = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y, 0u);
        const std::uint32_t b_sub_x = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_X, 0u);
        const std::uint32_t b_sub_y = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_SubrectBase_Y, 0u);
        const std::uint32_t o_sub_x = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X, 0u);
        const std::uint32_t o_sub_y = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y, 0u);

        std::uint32_t render_w = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, 0u);
        std::uint32_t render_h = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, 0u);
        if (!render_w) render_w = meta.width ? meta.width : static_cast<std::uint32_t>(c_desc.Width);
        if (!render_h) render_h = meta.height ? meta.height : static_cast<std::uint32_t>(c_desc.Height);

        std::uint32_t out_w = meta.out_width ? meta.out_width : static_cast<std::uint32_t>(o_desc.Width);
        std::uint32_t out_h = meta.out_height ? meta.out_height : static_cast<std::uint32_t>(o_desc.Height);

        if (c_sub_x + render_w > c_desc.Width || c_sub_y + render_h > c_desc.Height ||
            o_sub_x + out_w > o_desc.Width || o_sub_y + out_h > o_desc.Height ||
            render_w < 128u || render_h < 128u || out_w < 128u || out_h < 128u) {
            set_fallback_status(s, "Fallback: DLSS dimensions out of supported range");
            return false;
        }

        // Detect double-wide side-by-side stereo evaluation vs single-eye evaluation.
        const bool is_sbs = (out_w >= out_h * 2u) && ((out_w % 2u) == 0u) &&
                            (render_w >= render_h * 2u) && ((render_w % 2u) == 0u);
        const int eye_count = is_sbs ? 2 : 1;

        const auto xr_geom = current_xr_eye_geometry();
        const int create_flags = meta.flags_known
            ? meta.create_flags
            : (NVSDK_NGX_DLSS_Feature_Flags_MVLowRes | NVSDK_NGX_DLSS_Feature_Flags_IsHDR);
        const int perf_quality = meta.perf_quality_known
            ? meta.perf_quality
            : infer_perf_quality(is_sbs ? (render_w / 2u) : render_w, is_sbs ? (out_w / 2u) : out_w);

        int single_eye_slot = 0;
        bool shared_afr_history = false;
        int shared_afr_lane_eye = 0;
        if (!is_sbs) {
            if (out_w != s.last_eye_assign_out_w || out_h != s.last_eye_assign_out_h) {
                s.last_eye_assign_out_w = out_w;
                s.last_eye_assign_out_h = out_h;
                s.next_auto_eye = 0;
                s.sbs_input_atlas_seen = false;
            }
            const bool mv_low_res_eye = (create_flags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) != 0;
            const bool is_right_subrect = subrects_indicate_right_eye(
                o_sub_x, out_w, c_sub_x, render_w, d_sub_x, m_sub_x, mv_low_res_eye ? render_w : out_w);
            if (is_right_subrect) s.sbs_input_atlas_seen = true;
            const int proj_eye = common::infer_eye_from_ngx_params(caller_params, xr_geom);
            int explicit_eye = -1;
            std::uint64_t bind_source = 0u;
            if (proj_eye == 0 || proj_eye == 1) {
                explicit_eye = proj_eye;
                bind_source = 3u;
            } else if (meta.eye_hint == 0 || meta.eye_hint == 1) {
                explicit_eye = meta.eye_hint;
                bind_source = 1u;
            } else if (is_right_subrect) {
                explicit_eye = 1;
                bind_source = 2u;
            } else if (s.sbs_input_atlas_seen) {
                explicit_eye = 0;
                bind_source = 2u;
            }
            if (explicit_eye >= 0) {
                single_eye_slot = explicit_eye;
                auto& binding = s.handle_eye_assignment[meta.handle_id];
                const bool was_auto_only = !binding.explicit_seen && binding.logged_mask == 0u;
                // Only migrate a provisional auto-assigned lane on the first explicit
                // eye hint; once explicit hints are active, keep both (handle, 0) and
                // (handle, 1) lanes alive so shared single-handle stereo (e.g. REFramework)
                // never destroys and recreates DLSS sub-features on every eye alternation.
                if (was_auto_only && binding.last_eye != single_eye_slot) {
                    const std::uint64_t old_key =
                        (static_cast<std::uint64_t>(meta.handle_id) << 2) | static_cast<std::uint64_t>(binding.last_eye);
                    const std::uint64_t new_key =
                        (static_cast<std::uint64_t>(meta.handle_id) << 2) | static_cast<std::uint64_t>(single_eye_slot);
                    if (s.lanes.find(new_key) == s.lanes.end()) {
                        if (auto lit = s.lanes.find(old_key); lit != s.lanes.end()) {
                            EyeLane moved = std::move(lit->second);
                            moved.has_prev_crop = false;
                            moved.center.needs_reset = true;
                            moved.periph.needs_reset = true;
                            s.lanes.erase(lit);
                            s.lanes.emplace(new_key, std::move(moved));
                        }
                    }
                }
                binding.last_eye = single_eye_slot;
                binding.explicit_seen = true;
                binding.out_w = out_w;
                binding.out_h = out_h;
                if (binding.first_explicit_eye < 0) {
                    binding.first_explicit_eye = single_eye_slot;
                }
                const std::uint8_t bit = static_cast<std::uint8_t>(1u << single_eye_slot);
                if ((binding.logged_mask & bit) == 0u) {
                    binding.logged_mask |= bit;
                    diag_log(s, "eye_hint_bound", meta.handle_id, static_cast<std::uint64_t>(single_eye_slot), bind_source);
                }
                // Single-handle non-SBS AFR (e.g. stock REFramework Use AFR / stock UEVR AFR
                // without Ghosting Fix): the game has one engine view state and one DLSS handle,
                // so its motion vectors point to the opposite eye (frame N-1). Keep one shared
                // DLSS temporal lane while still alternating eye_idx for canted optical center
                // and gaze placement; never engages on 2-handle Native Stereo or SBS atlases.
                if (!s.sbs_input_atlas_seen && !is_right_subrect &&
                    binding.logged_mask == 3u && binding.first_explicit_eye >= 0) {
                    shared_afr_history = true;
                    shared_afr_lane_eye = binding.first_explicit_eye;
                    if (!binding.shared_afr_logged) {
                        binding.shared_afr_logged = true;
                        diag_log(s, "shared_afr_lane", meta.handle_id, static_cast<std::uint64_t>(shared_afr_lane_eye), bind_source);
                    }
                }
            } else {
                auto it = s.handle_eye_assignment.find(meta.handle_id);
                if (it == s.handle_eye_assignment.end()) {
                    single_eye_slot = common::pick_auto_eye_slot(
                        s.handle_eye_assignment, meta.handle_id, out_w, out_h, s.next_auto_eye);
                    s.handle_eye_assignment[meta.handle_id] =
                        common::HandleEyeBinding{single_eye_slot, false, 0u, out_w, out_h};
                    diag_log(s, "eye_hint_bound", meta.handle_id, static_cast<std::uint64_t>(single_eye_slot), 0u);
                } else {
                    it->second.out_w = out_w;
                    it->second.out_h = out_h;
                    single_eye_slot = it->second.last_eye;
                }
            }
        }

        const ULONGLONG now_ms = GetTickCount64();
        record_dlss_eval_interval(s);
        harvest_engine_timings(s);
        ensure_timing_resolution(s, render_w, render_h, out_w, out_h);
        s.passes_per_frame = (meta.luke_detected || is_sbs) ? 1u : 2u;

        // Auto-calibrate 8 baseline frames on first enable or resolution change
        // so P25 GPU ms saved and % gain are measured directly on the user's GPU.
        if (s.dev_ctx.timing_ready() && !s.baseline_valid &&
            s.baseline_queued < 8u && s.baseline_calibrate_attempts < 20u) {
            ++s.baseline_calibrate_attempts;
            s.fallback = false;
            s.message = "Measuring baseline DLSS GPU time...";
            return false;
        }

        // Phase A: resolve geometry & ensure DLSS sub-features BEFORE starting the GPU timer,
        // so feature creation / history resets never pollute the steady-state GPU time.
        struct EyePassPrep {
            int eye_idx{};
            EyeLane* lane{};
            EyeFoveatedLayout layout{};
            bool run_periph_dlss{};
            bool periph_needs_pack{};
        };
        EyePassPrep preps[2]{};
        bool any_created_or_reset = (get_or<int>(caller_params, NVSDK_NGX_Parameter_Reset, 0) != 0);

        for (int pass = 0; pass < eye_count; ++pass) {
            const int eye_idx = is_sbs ? pass : single_eye_slot;
            const int lane_eye = (!is_sbs && shared_afr_history) ? shared_afr_lane_eye : eye_idx;
            const std::uint64_t lane_key =
                (static_cast<std::uint64_t>(meta.handle_id) << 2) | static_cast<std::uint64_t>(lane_eye);
            EyeLane& lane = s.lanes[lane_key];

            // Debounce size/preset changes (rebuild triggers) while letting offset/feather/debug update live.
            const bool rebuild_param_differs =
                !lane.has_committed ||
                std::fabs(lane.committed_width - s.config.center_width) > 0.001f ||
                std::fabs(lane.committed_height - s.config.center_height) > 0.001f ||
                std::fabs(lane.committed_guard - s.config.history_guard) > 0.001f ||
                lane.committed_center_preset != s.config.center_preset ||
                lane.committed_periph_preset != s.config.periphery_preset ||
                lane.committed_periph_scale != s.config.periphery_scale;

            if (!lane.has_committed) {
                lane.has_committed = true;
                lane.committed_width = s.config.center_width;
                lane.committed_height = s.config.center_height;
                lane.committed_guard = s.config.history_guard;
                lane.committed_center_preset = s.config.center_preset;
                lane.committed_periph_preset = s.config.periphery_preset;
                lane.committed_periph_scale = s.config.periphery_scale;
                lane.change_pending = false;
            } else if (rebuild_param_differs) {
                if (!lane.change_pending) {
                    lane.change_pending = true;
                    lane.pending_change_since = now_ms;
                } else if (now_ms >= lane.pending_change_since &&
                           (now_ms - lane.pending_change_since) >= kRebuildDebounceMs) {
                    lane.committed_width = s.config.center_width;
                    lane.committed_height = s.config.center_height;
                    lane.committed_guard = s.config.history_guard;
                    lane.committed_center_preset = s.config.center_preset;
                    lane.committed_periph_preset = s.config.periphery_preset;
                    lane.committed_periph_scale = s.config.periphery_scale;
                    lane.change_pending = false;
                    reset_foveated_timing_samples(s);
                }
            } else {
                lane.change_pending = false;
            }

            const int geom_eye = s.config.swap_eyes ? (eye_idx ^ 1) : eye_idx;
            const bool dynamic_mode = (s.config.mode == 1);
            BoxParams bp{};
            bp.center_width = lane.committed_width;
            bp.center_height = lane.committed_height;
            bp.offset_x = dynamic_mode ? 0.0f : (s.config.swap_eyes ? -s.config.offset_x : s.config.offset_x);
            bp.offset_y = dynamic_mode ? 0.0f : s.config.offset_y;
            bp.transition = s.config.transition;
            bp.history_guard = lane.committed_guard;
            bp.periphery_scale = lane.committed_periph_scale;
            bp.use_optical_center = dynamic_mode ? true : s.config.use_optical_center;

            // Fixed fallback optical center in DLSS buffer space (not post-crop swapchain space):
            // - If the game's DLSS projection matrix supplied an exact optical center, use it.
            // - For Luke Ross R.E.A.L. VR, the game renders a symmetric DLSS buffer (0.5, 0.5)
            //   and crops the asymmetric OpenXR eye FOV afterward; applying XrFovf before the
            //   crop double-shifts left eye right and right eye left.
            // - For native VR / UEVR titles rendering the OpenXR frustum directly, use XrFovf.
            EyeOpticalCenter fixed_optical{};
            if (meta.dlss_optical_valid) {
                fixed_optical = {meta.dlss_optical_u, meta.dlss_optical_v, true};
            } else if (meta.luke_detected) {
                fixed_optical = {0.5f, 0.5f, true};
            } else {
                fixed_optical = xr_geom.optical[static_cast<std::size_t>(geom_eye)];
            }
            const float fb_u = (s.config.use_optical_center && fixed_optical.valid) ? fixed_optical.u : 0.5f;
            const float fb_v = (s.config.use_optical_center && fixed_optical.valid) ? fixed_optical.v : 0.5f;

            EyeOpticalCenter eye_optical = fixed_optical;
            if (dynamic_mode) {
                const bool fresh_tracked =
                    xr_geom.gaze.valid && xr_geom.gaze.tracked &&
                    xr_geom.gaze_sample_ms != 0 && now_ms >= xr_geom.gaze_sample_ms &&
                    (now_ms - xr_geom.gaze_sample_ms) <= kGazeBlinkHoldMs;
                EyeProjectionInfo dlss_proj{};
                dlss_proj.optical_valid = meta.dlss_optical_valid;
                dlss_proj.optical_u = meta.dlss_optical_u;
                dlss_proj.optical_v = meta.dlss_optical_v;
                dlss_proj.focal_valid = meta.dlss_focal_valid;
                dlss_proj.focal_x = meta.dlss_focal_x;
                dlss_proj.focal_y = meta.dlss_focal_y;

                EyeOpticalCenter raw_gaze{};
                if (fresh_tracked) {
                    raw_gaze = project_gaze_to_eye_uv(
                        xr_geom.gaze,
                        xr_geom.fov[static_cast<std::size_t>(geom_eye)],
                        xr_geom.eye_orient_view[static_cast<std::size_t>(geom_eye)],
                        xr_geom.eye_orient_valid,
                        meta.luke_detected,
                        dlss_proj);
                }
                const EyeOpticalCenter filtered = filter_gaze_uv(
                    lane.gaze_filter[static_cast<std::size_t>(geom_eye & 1)],
                    raw_gaze.u, raw_gaze.v,
                    fresh_tracked && raw_gaze.valid,
                    fb_u, fb_v,
                    s.config.gaze_smoothing,
                    now_ms);
                // In Dynamic mode, horizontal/vertical offset act as unmirrored eye-tracker calibration nudges.
                eye_optical.u = std::clamp(filtered.u + std::clamp(s.config.offset_x, -0.25f, 0.25f), 0.05f, 0.95f);
                eye_optical.v = std::clamp(filtered.v + std::clamp(s.config.offset_y, -0.25f, 0.25f), 0.05f, 0.95f);
                eye_optical.valid = true;

                if (pass == 0) {
                    const bool live_lock =
                        xr_geom.gaze.valid && xr_geom.gaze_sample_ms != 0 &&
                        now_ms >= xr_geom.gaze_sample_ms &&
                        (now_ms - xr_geom.gaze_sample_ms) <= kGazeBlinkHoldMs;
                    s.eye_tracking_active = live_lock;
                    s.gaze_u = eye_optical.u;
                    s.gaze_v = eye_optical.v;
                }
            } else if (pass == 0) {
                s.eye_tracking_active = false;
                s.gaze_u = fb_u;
                s.gaze_v = fb_v;
            }

            // When OpenXR submits a cropped subImage.imageRect inside a full-eye
            // swapchain texture (e.g. UEVR symmetric oversized render targets),
            // map FOV/gaze UV and box extent from imageRect space into eye-buffer space.
            const auto& eye_sub = xr_geom.sub_image[static_cast<std::size_t>(geom_eye)];
            const std::uint32_t eye_out_w = is_sbs ? (out_w / 2u) : out_w;
            if (!meta.luke_detected && !meta.dlss_optical_valid &&
                buffer_uses_sub_image_crop(eye_out_w, out_h, eye_sub)) {
                if (!dynamic_mode) {
                    eye_optical = {fb_u, fb_v, true};
                }
                eye_optical = map_fov_uv_to_eye_buffer(eye_optical, eye_sub);
                const float su = eye_sub.u1 - eye_sub.u0;
                const float sv = eye_sub.v1 - eye_sub.v0;
                bp.center_width *= su;
                bp.center_height *= sv;
                bp.offset_x *= su;
                bp.offset_y *= sv;
                bp.use_optical_center = true;
            }

            const EyeFoveatedLayout layout = compute_eye_layout(
                c_sub_x, c_sub_y, render_w, render_h,
                o_sub_x, o_sub_y, out_w, out_h,
                eye_idx, eye_count,
                eye_optical,
                bp);
            if (!layout.valid) {
                set_fallback_status(s, "Fallback: invalid foveated layout geometry");
                return false;
            }

            const std::uint32_t center_ngx_preset = meta.is_ray_reconstruction
                ? rr_center_preset_to_ngx(lane.committed_center_preset)
                : center_preset_to_ngx(lane.committed_center_preset);
            const bool run_periph_dlss = lane.committed_periph_preset > 0;
            const std::uint32_t periph_ngx_preset = meta.is_ray_reconstruction
                ? rr_periphery_preset_to_ngx(lane.committed_periph_preset)
                : periphery_preset_to_ngx(lane.committed_periph_preset);

            const DXGI_FORMAT color_scratch_fmt = choose_color_scratch_format(c_desc.Format);
            const DXGI_FORMAT output_scratch_fmt = choose_color_scratch_format(o_desc.Format);
            bool created_center = false;
            if (!ensure_subfeature(
                    s, lane.center, dev_out.Get(), list, *ngx,
                    layout.center_render_w, layout.center_render_h,
                    layout.center_out_w, layout.center_out_h,
                    create_flags, perf_quality, center_ngx_preset,
                    meta.creation_node_mask, meta.visibility_node_mask,
                    color_scratch_fmt, output_scratch_fmt,
                    mv_scratch_fmt, true, use_bias, mv_low_res, meta, &created_center)) {
                set_fallback_status(s, meta.is_ray_reconstruction
                    ? "Fallback: center DLSS RR feature creation failed"
                    : "Fallback: center DLSS feature creation failed");
                return false;
            }
            if (created_center) lane.has_prev_crop = false;
            if (created_center || lane.center.needs_reset) any_created_or_reset = true;

            const bool periph_needs_pack =
                run_periph_dlss &&
                (lane.committed_periph_scale < 100 || is_sbs ||
                 c_sub_x != 0u || c_sub_y != 0u || d_sub_x != 0u || d_sub_y != 0u ||
                 m_sub_x != 0u || m_sub_y != 0u);
            if (run_periph_dlss) {
                bool created_periph = false;
                if (!ensure_subfeature(
                        s, lane.periph, dev_out.Get(), list, *ngx,
                        layout.periph_render_w, layout.periph_render_h,
                        layout.periph_out_w, layout.periph_out_h,
                        create_flags, perf_quality, periph_ngx_preset,
                        meta.creation_node_mask, meta.visibility_node_mask,
                        color_scratch_fmt, output_scratch_fmt,
                        mv_scratch_fmt, periph_needs_pack, use_bias && periph_needs_pack, mv_low_res, meta, &created_periph)) {
                    set_fallback_status(s, meta.is_ray_reconstruction
                        ? "Fallback: periphery DLSS RR feature creation failed"
                        : "Fallback: periphery DLSS feature creation failed");
                    return false;
                }
                if (created_periph || lane.periph.needs_reset) any_created_or_reset = true;
            } else if (lane.periph.handle || lane.periph.scratch_output.resource) {
                lane.periph.retire(s.retired, s.eval_counter);
            }

            preps[pass] = EyePassPrep{eye_idx, &lane, layout, run_periph_dlss, periph_needs_pack};
        }

        const int foveated_timing_token = !any_created_or_reset
            ? s.dev_ctx.begin_timing(list, false, render_w & ~15u, render_h & ~15u, out_w, out_h)
            : -1;

        // Phase B: execute pack, DLSS evaluations, and composite for 1 or 2 eyes.
        for (int pass = 0; pass < eye_count; ++pass) {
            const int eye_idx = preps[pass].eye_idx;
            EyeLane& lane = *preps[pass].lane;
            const EyeFoveatedLayout& layout = preps[pass].layout;
            const bool run_periph_dlss = preps[pass].run_periph_dlss;
            const bool periph_needs_pack = preps[pass].periph_needs_pack;

            // Relative crop origin inside this eye's render subrect.
            const std::uint32_t rel_rx = layout.center_render_x - c_sub_x;
            const std::uint32_t rel_ry = layout.center_render_y - c_sub_y;
            const std::uint32_t eye_rel_x = layout.eye_render_x - c_sub_x;
            const std::uint32_t eye_rel_y = layout.eye_render_y - c_sub_y;
            const std::uint32_t mv_crop_x = static_cast<std::uint32_t>(std::lround(layout.eval_u0 * layout.eye_output_w));
            const std::uint32_t mv_crop_y = static_cast<std::uint32_t>(std::lround(layout.eval_v0 * layout.eye_output_h));

            // Frame-to-frame crop origin delta -> additive MV compensation so DLSS temporal
            // history tracks moving crops seamlessly during Dynamic eye-tracked gaze shifts.
            const float caller_mv_scale_x = get_or<float>(caller_params, NVSDK_NGX_Parameter_MV_Scale_X, 1.0f);
            const float caller_mv_scale_y = get_or<float>(caller_params, NVSDK_NGX_Parameter_MV_Scale_Y, 1.0f);
            std::array<float, 2> mv_delta_render{0.0f, 0.0f};
            std::array<float, 2> mv_delta_full{0.0f, 0.0f};
            const bool cross_eye_hop = shared_afr_history &&
                lane.prev_eye_idx >= 0 && lane.prev_eye_idx != eye_idx;
            if (lane.has_prev_crop && !lane.center.needs_reset) {
                const int dx_r = static_cast<int>(layout.center_render_x) - static_cast<int>(lane.prev_center_rx);
                const int dy_r = static_cast<int>(layout.center_render_y) - static_cast<int>(lane.prev_center_ry);
                if (!cross_eye_hop &&
                    (std::abs(dx_r) >= static_cast<int>(layout.center_render_w) ||
                     std::abs(dy_r) >= static_cast<int>(layout.center_render_h))) {
                    // Extreme teleport jump with zero history overlap -> clean DLSS reset.
                    lane.center.needs_reset = true;
                } else {
                    mv_delta_render = compute_crop_shift_mv_delta(dx_r, dy_r, caller_mv_scale_x, caller_mv_scale_y);
                    const int dx_o = static_cast<int>(mv_crop_x) - static_cast<int>(lane.prev_center_mv_ox);
                    const int dy_o = static_cast<int>(mv_crop_y) - static_cast<int>(lane.prev_center_mv_oy);
                    mv_delta_full = compute_crop_shift_mv_delta(dx_o, dy_o, caller_mv_scale_x, caller_mv_scale_y);
                }
            }
            lane.has_prev_crop = true;
            lane.prev_eye_idx = eye_idx;
            lane.prev_center_rx = layout.center_render_x;
            lane.prev_center_ry = layout.center_render_y;
            lane.prev_center_mv_ox = mv_crop_x;
            lane.prev_center_mv_oy = mv_crop_y;

            ID3D12DescriptorHeap* heaps[] = {s.dev_ctx.srv_uav_heap.Get()};
            list->SetDescriptorHeaps(1, heaps);

            // --- Step 1: Pack zero-origin center crop inputs ---
            lane.center.scratch_color.transition(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            lane.center.scratch_depth.transition(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            lane.center.scratch_mv.transition(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            if (use_bias) lane.center.scratch_bias.transition(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

            {
                const UINT slice = s.dev_ctx.allocate_slice();
                create_tex_srv(dev_out.Get(), src_color, c_srv_fmt, s.dev_ctx.cpu_handle(slice, 0));
                create_tex_srv(dev_out.Get(), src_depth, d_srv_fmt, s.dev_ctx.cpu_handle(slice, 1));
                create_tex_srv(dev_out.Get(), src_mv, m_srv_fmt, s.dev_ctx.cpu_handle(slice, 2));
                create_tex_srv(dev_out.Get(), use_bias ? src_bias : nullptr, b_srv_fmt, s.dev_ctx.cpu_handle(slice, 3));

                create_tex_uav(dev_out.Get(), lane.center.scratch_color.resource.Get(), lane.center.scratch_color.format, s.dev_ctx.cpu_handle(slice, 4));
                create_tex_uav(dev_out.Get(), lane.center.scratch_depth.resource.Get(), DXGI_FORMAT_R32_FLOAT, s.dev_ctx.cpu_handle(slice, 5));
                create_tex_uav(dev_out.Get(), mv_low_res ? lane.center.scratch_mv.resource.Get() : nullptr, mv_scratch_fmt, s.dev_ctx.cpu_handle(slice, 6));
                create_tex_uav(dev_out.Get(), use_bias ? lane.center.scratch_bias.resource.Get() : nullptr, DXGI_FORMAT_R8_UNORM, s.dev_ctx.cpu_handle(slice, 7));

                PackConstants pc{};
                pc.dst_size[0] = layout.center_render_w;
                pc.dst_size[1] = layout.center_render_h;
                pc.src_color_origin[0] = c_sub_x + rel_rx;
                pc.src_color_origin[1] = c_sub_y + rel_ry;
                pc.src_depth_origin[0] = d_sub_x + rel_rx;
                pc.src_depth_origin[1] = d_sub_y + rel_ry;
                pc.src_mv_origin[0] = m_sub_x + rel_rx;
                pc.src_mv_origin[1] = m_sub_y + rel_ry;
                pc.src_bias_origin[0] = b_sub_x + rel_rx;
                pc.src_bias_origin[1] = b_sub_y + rel_ry;
                pc.src_color_extent[0] = layout.center_render_w;
                pc.src_color_extent[1] = layout.center_render_h;
                pc.src_depth_extent[0] = layout.center_render_w;
                pc.src_depth_extent[1] = layout.center_render_h;
                pc.src_mv_extent[0] = layout.center_render_w;
                pc.src_mv_extent[1] = layout.center_render_h;
                pc.src_bias_extent[0] = layout.center_render_w;
                pc.src_bias_extent[1] = layout.center_render_h;
                pc.src_color_max[0] = static_cast<std::uint32_t>(c_desc.Width) - 1u;
                pc.src_color_max[1] = static_cast<std::uint32_t>(c_desc.Height) - 1u;
                pc.src_depth_max[0] = static_cast<std::uint32_t>(d_desc.Width) - 1u;
                pc.src_depth_max[1] = static_cast<std::uint32_t>(d_desc.Height) - 1u;
                pc.src_mv_max[0] = static_cast<std::uint32_t>(m_desc.Width) - 1u;
                pc.src_mv_max[1] = static_cast<std::uint32_t>(m_desc.Height) - 1u;
                if (use_bias) {
                    const auto bd = src_bias->GetDesc();
                    pc.src_bias_max[0] = static_cast<std::uint32_t>(bd.Width) - 1u;
                    pc.src_bias_max[1] = static_cast<std::uint32_t>(bd.Height) - 1u;
                }
                pc.mv_delta[0] = mv_delta_render[0];
                pc.mv_delta[1] = mv_delta_render[1];
                pc.flags = (use_bias ? 1u : 0u) | (mv_low_res ? 0u : 2u);

                list->SetComputeRootSignature(s.dev_ctx.pipelines.pack_rs.Get());
                list->SetPipelineState(s.dev_ctx.pipelines.pack_center_pso.Get());
                list->SetComputeRoot32BitConstants(0, sizeof(PackConstants) / 4u, &pc, 0);
                list->SetComputeRootDescriptorTable(1, s.dev_ctx.gpu_handle(slice, 0));
                list->SetComputeRootDescriptorTable(2, s.dev_ctx.gpu_handle(slice, 4));
                list->Dispatch((layout.center_render_w + 7u) / 8u, (layout.center_render_h + 7u) / 8u, 1u);
            }

            if (!mv_low_res) {
                const UINT slice = s.dev_ctx.allocate_slice();
                create_null_srv(dev_out.Get(), s.dev_ctx.cpu_handle(slice, 0), DXGI_FORMAT_R8_UNORM);
                create_null_srv(dev_out.Get(), s.dev_ctx.cpu_handle(slice, 1), DXGI_FORMAT_R8_UNORM);
                create_tex_srv(dev_out.Get(), src_mv, m_srv_fmt, s.dev_ctx.cpu_handle(slice, 2));
                create_null_srv(dev_out.Get(), s.dev_ctx.cpu_handle(slice, 3), DXGI_FORMAT_R8_UNORM);
                create_null_uav(dev_out.Get(), s.dev_ctx.cpu_handle(slice, 4), DXGI_FORMAT_R8_UNORM);
                create_null_uav(dev_out.Get(), s.dev_ctx.cpu_handle(slice, 5), DXGI_FORMAT_R8_UNORM);
                create_tex_uav(dev_out.Get(), lane.center.scratch_mv.resource.Get(), mv_scratch_fmt, s.dev_ctx.cpu_handle(slice, 6));
                create_null_uav(dev_out.Get(), s.dev_ctx.cpu_handle(slice, 7), DXGI_FORMAT_R8_UNORM);

                PackConstants pc{};
                pc.dst_size[0] = layout.center_out_w;
                pc.dst_size[1] = layout.center_out_h;
                const std::uint32_t mv_eye_x = m_sub_x + (is_sbs && eye_idx == 1 ? layout.eye_output_w : 0u);
                pc.src_mv_origin[0] = mv_eye_x + mv_crop_x;
                pc.src_mv_origin[1] = m_sub_y + mv_crop_y;
                pc.src_mv_extent[0] = layout.center_out_w;
                pc.src_mv_extent[1] = layout.center_out_h;
                pc.src_mv_max[0] = static_cast<std::uint32_t>(m_desc.Width) - 1u;
                pc.src_mv_max[1] = static_cast<std::uint32_t>(m_desc.Height) - 1u;
                pc.mv_delta[0] = mv_delta_full[0];
                pc.mv_delta[1] = mv_delta_full[1];

                list->SetComputeRootSignature(s.dev_ctx.pipelines.pack_rs.Get());
                list->SetPipelineState(s.dev_ctx.pipelines.pack_mv_full_pso.Get());
                list->SetComputeRoot32BitConstants(0, sizeof(PackConstants) / 4u, &pc, 0);
                list->SetComputeRootDescriptorTable(1, s.dev_ctx.gpu_handle(slice, 0));
                list->SetComputeRootDescriptorTable(2, s.dev_ctx.gpu_handle(slice, 4));
                list->Dispatch((layout.center_out_w + 7u) / 8u, (layout.center_out_h + 7u) / 8u, 1u);
            }

            // --- Step 2: Optional periphery downsample/pack ---
            if (run_periph_dlss && periph_needs_pack) {
                lane.periph.scratch_color.transition(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                lane.periph.scratch_depth.transition(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                lane.periph.scratch_mv.transition(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                if (use_bias) lane.periph.scratch_bias.transition(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

                const UINT slice = s.dev_ctx.allocate_slice();
                create_tex_srv(dev_out.Get(), src_color, c_srv_fmt, s.dev_ctx.cpu_handle(slice, 0));
                create_tex_srv(dev_out.Get(), src_depth, d_srv_fmt, s.dev_ctx.cpu_handle(slice, 1));
                create_tex_srv(dev_out.Get(), src_mv, m_srv_fmt, s.dev_ctx.cpu_handle(slice, 2));
                create_tex_srv(dev_out.Get(), use_bias ? src_bias : nullptr, b_srv_fmt, s.dev_ctx.cpu_handle(slice, 3));

                create_tex_uav(dev_out.Get(), lane.periph.scratch_color.resource.Get(), lane.periph.scratch_color.format, s.dev_ctx.cpu_handle(slice, 4));
                create_tex_uav(dev_out.Get(), lane.periph.scratch_depth.resource.Get(), DXGI_FORMAT_R32_FLOAT, s.dev_ctx.cpu_handle(slice, 5));
                create_tex_uav(dev_out.Get(), mv_low_res ? lane.periph.scratch_mv.resource.Get() : nullptr, mv_scratch_fmt, s.dev_ctx.cpu_handle(slice, 6));
                create_tex_uav(dev_out.Get(), use_bias ? lane.periph.scratch_bias.resource.Get() : nullptr, DXGI_FORMAT_R8_UNORM, s.dev_ctx.cpu_handle(slice, 7));

                PackConstants pc{};
                pc.dst_size[0] = layout.periph_render_w;
                pc.dst_size[1] = layout.periph_render_h;
                pc.src_color_origin[0] = c_sub_x + eye_rel_x;
                pc.src_color_origin[1] = c_sub_y + eye_rel_y;
                pc.src_depth_origin[0] = d_sub_x + eye_rel_x;
                pc.src_depth_origin[1] = d_sub_y + eye_rel_y;
                pc.src_mv_origin[0] = m_sub_x + eye_rel_x;
                pc.src_mv_origin[1] = m_sub_y + eye_rel_y;
                pc.src_bias_origin[0] = b_sub_x + eye_rel_x;
                pc.src_bias_origin[1] = b_sub_y + eye_rel_y;
                pc.src_color_extent[0] = layout.eye_render_w;
                pc.src_color_extent[1] = layout.eye_render_h;
                pc.src_depth_extent[0] = layout.eye_render_w;
                pc.src_depth_extent[1] = layout.eye_render_h;
                pc.src_mv_extent[0] = layout.eye_render_w;
                pc.src_mv_extent[1] = layout.eye_render_h;
                pc.src_bias_extent[0] = layout.eye_render_w;
                pc.src_bias_extent[1] = layout.eye_render_h;
                pc.src_color_max[0] = static_cast<std::uint32_t>(c_desc.Width) - 1u;
                pc.src_color_max[1] = static_cast<std::uint32_t>(c_desc.Height) - 1u;
                pc.src_depth_max[0] = static_cast<std::uint32_t>(d_desc.Width) - 1u;
                pc.src_depth_max[1] = static_cast<std::uint32_t>(d_desc.Height) - 1u;
                pc.src_mv_max[0] = static_cast<std::uint32_t>(m_desc.Width) - 1u;
                pc.src_mv_max[1] = static_cast<std::uint32_t>(m_desc.Height) - 1u;
                if (use_bias) {
                    const auto bd = src_bias->GetDesc();
                    pc.src_bias_max[0] = static_cast<std::uint32_t>(bd.Width) - 1u;
                    pc.src_bias_max[1] = static_cast<std::uint32_t>(bd.Height) - 1u;
                }
                pc.flags = (use_bias ? 1u : 0u) | (mv_low_res ? 0u : 2u);

                list->SetComputeRootSignature(s.dev_ctx.pipelines.pack_rs.Get());
                list->SetPipelineState(s.dev_ctx.pipelines.downsample_periph_pso.Get());
                list->SetComputeRoot32BitConstants(0, sizeof(PackConstants) / 4u, &pc, 0);
                list->SetComputeRootDescriptorTable(1, s.dev_ctx.gpu_handle(slice, 0));
                list->SetComputeRootDescriptorTable(2, s.dev_ctx.gpu_handle(slice, 4));
                list->Dispatch((layout.periph_render_w + 7u) / 8u, (layout.periph_render_h + 7u) / 8u, 1u);

                if (!mv_low_res) {
                    const UINT mv_slice = s.dev_ctx.allocate_slice();
                    create_null_srv(dev_out.Get(), s.dev_ctx.cpu_handle(mv_slice, 0), DXGI_FORMAT_R8_UNORM);
                    create_null_srv(dev_out.Get(), s.dev_ctx.cpu_handle(mv_slice, 1), DXGI_FORMAT_R8_UNORM);
                    create_tex_srv(dev_out.Get(), src_mv, m_srv_fmt, s.dev_ctx.cpu_handle(mv_slice, 2));
                    create_null_srv(dev_out.Get(), s.dev_ctx.cpu_handle(mv_slice, 3), DXGI_FORMAT_R8_UNORM);
                    create_null_uav(dev_out.Get(), s.dev_ctx.cpu_handle(mv_slice, 4), DXGI_FORMAT_R8_UNORM);
                    create_null_uav(dev_out.Get(), s.dev_ctx.cpu_handle(mv_slice, 5), DXGI_FORMAT_R8_UNORM);
                    create_tex_uav(dev_out.Get(), lane.periph.scratch_mv.resource.Get(), mv_scratch_fmt, s.dev_ctx.cpu_handle(mv_slice, 6));
                    create_null_uav(dev_out.Get(), s.dev_ctx.cpu_handle(mv_slice, 7), DXGI_FORMAT_R8_UNORM);

                    PackConstants mpc{};
                    mpc.dst_size[0] = layout.periph_out_w;
                    mpc.dst_size[1] = layout.periph_out_h;
                    mpc.src_mv_origin[0] = m_sub_x + (is_sbs && eye_idx == 1 ? layout.eye_output_w : 0u);
                    mpc.src_mv_origin[1] = m_sub_y;
                    mpc.src_mv_extent[0] = layout.eye_output_w;
                    mpc.src_mv_extent[1] = layout.eye_output_h;
                    mpc.src_mv_max[0] = static_cast<std::uint32_t>(m_desc.Width) - 1u;
                    mpc.src_mv_max[1] = static_cast<std::uint32_t>(m_desc.Height) - 1u;

                    list->SetPipelineState(s.dev_ctx.pipelines.pack_mv_full_pso.Get());
                    list->SetComputeRoot32BitConstants(0, sizeof(PackConstants) / 4u, &mpc, 0);
                    list->SetComputeRootDescriptorTable(1, s.dev_ctx.gpu_handle(mv_slice, 0));
                    list->SetComputeRootDescriptorTable(2, s.dev_ctx.gpu_handle(mv_slice, 4));
                    list->Dispatch((layout.periph_out_w + 7u) / 8u, (layout.periph_out_h + 7u) / 8u, 1u);
                }
            }

            // --- Step 2b: Optional Ray Reconstruction auxiliary G-buffer pack ---
            auto pack_rr_aux_set = [&](SubFeature& sub, std::uint32_t dst_w, std::uint32_t dst_h,
                                       std::uint32_t base_rel_x, std::uint32_t base_rel_y,
                                       std::uint32_t src_ext_w, std::uint32_t src_ext_h,
                                       bool downsample) -> bool {
                std::vector<ComPtr<ID3D12Resource>> retire_bag;
                for (std::size_t i = 0; i < common::kRrAuxCount; ++i) {
                    const auto& desc = common::kRrAuxParams[i];
                    ID3D12Resource* src_aux = get_or<ID3D12Resource*>(caller_params, desc.resource_key, nullptr);
                    if (!src_aux) {
                        sub.params->Set(desc.resource_key, static_cast<ID3D12Resource*>(nullptr));
                        continue;
                    }
                    const auto ad = src_aux->GetDesc();
                    if (ad.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || ad.DepthOrArraySize != 1 || ad.SampleDesc.Count != 1) {
                        return false;
                    }
                    const DXGI_FORMAT fmt = common::srv_uav_format_for_rr_aux(ad.Format);
                    if (fmt == DXGI_FORMAT_UNKNOWN) return false;
                    if (FAILED(sub.scratch_rr_aux[i].ensure(dev_out.Get(), dst_w, dst_h, fmt, retire_bag))) {
                        return false;
                    }
                    sub.scratch_rr_aux[i].transition(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

                    const std::uint32_t ax = desc.subrect_x_key ? get_or<std::uint32_t>(caller_params, desc.subrect_x_key, 0u) : c_sub_x;
                    const std::uint32_t ay = desc.subrect_y_key ? get_or<std::uint32_t>(caller_params, desc.subrect_y_key, 0u) : c_sub_y;
                    const UINT slice = s.dev_ctx.allocate_slice();
                    create_tex_srv(dev_out.Get(), src_aux, fmt, s.dev_ctx.cpu_handle(slice, 0));
                    create_null_srv(dev_out.Get(), s.dev_ctx.cpu_handle(slice, 1), DXGI_FORMAT_R8_UNORM);
                    create_null_srv(dev_out.Get(), s.dev_ctx.cpu_handle(slice, 2), DXGI_FORMAT_R8_UNORM);
                    create_null_srv(dev_out.Get(), s.dev_ctx.cpu_handle(slice, 3), DXGI_FORMAT_R8_UNORM);
                    create_tex_uav(dev_out.Get(), sub.scratch_rr_aux[i].resource.Get(), fmt, s.dev_ctx.cpu_handle(slice, 4));
                    create_null_uav(dev_out.Get(), s.dev_ctx.cpu_handle(slice, 5), DXGI_FORMAT_R8_UNORM);
                    create_null_uav(dev_out.Get(), s.dev_ctx.cpu_handle(slice, 6), DXGI_FORMAT_R8_UNORM);
                    create_null_uav(dev_out.Get(), s.dev_ctx.cpu_handle(slice, 7), DXGI_FORMAT_R8_UNORM);

                    PackConstants apc{};
                    apc.dst_size[0] = dst_w;
                    apc.dst_size[1] = dst_h;
                    apc.src_color_origin[0] = ax + base_rel_x;
                    apc.src_color_origin[1] = ay + base_rel_y;
                    apc.src_color_extent[0] = src_ext_w;
                    apc.src_color_extent[1] = src_ext_h;
                    apc.src_color_max[0] = static_cast<std::uint32_t>(ad.Width) - 1u;
                    apc.src_color_max[1] = static_cast<std::uint32_t>(ad.Height) - 1u;
                    apc.flags = downsample ? 4u : 0u;

                    list->SetComputeRootSignature(s.dev_ctx.pipelines.pack_rs.Get());
                    list->SetPipelineState(s.dev_ctx.pipelines.pack_aux_pso.Get());
                    list->SetComputeRoot32BitConstants(0, sizeof(PackConstants) / 4u, &apc, 0);
                    list->SetComputeRootDescriptorTable(1, s.dev_ctx.gpu_handle(slice, 0));
                    list->SetComputeRootDescriptorTable(2, s.dev_ctx.gpu_handle(slice, 4));
                    list->Dispatch((dst_w + 7u) / 8u, (dst_h + 7u) / 8u, 1u);

                    sub.scratch_rr_aux[i].transition(list, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    sub.params->Set(desc.resource_key, sub.scratch_rr_aux[i].resource.Get());
                }
                if (!retire_bag.empty()) {
                    RetiredItem item{};
                    item.retire_after_eval = s.eval_counter + kRetireDelayEvals;
                    item.resources = std::move(retire_bag);
                    s.retired.push_back(std::move(item));
                }
                return true;
            };

            if (meta.is_ray_reconstruction) {
                if (!pack_rr_aux_set(lane.center, layout.center_render_w, layout.center_render_h,
                        rel_rx, rel_ry, layout.center_render_w, layout.center_render_h, false)) {
                    set_fallback_status(s, "Fallback: unsupported D3D12 RR G-buffer format");
                    return false;
                }
                if (run_periph_dlss && periph_needs_pack) {
                    if (!pack_rr_aux_set(lane.periph, layout.periph_render_w, layout.periph_render_h,
                            eye_rel_x, eye_rel_y, layout.eye_render_w, layout.eye_render_h, true)) {
                        set_fallback_status(s, "Fallback: unsupported D3D12 periphery RR G-buffer format");
                        return false;
                    }
                }
            }

            // --- Step 3: Evaluate Center DLSS ---
            lane.center.scratch_color.transition(list, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            lane.center.scratch_depth.transition(list, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            lane.center.scratch_mv.transition(list, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (use_bias) lane.center.scratch_bias.transition(list, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            lane.center.scratch_output.transition(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

            {
                auto* cp = lane.center.params;
                cp->Set(NVSDK_NGX_Parameter_Color, lane.center.scratch_color.resource.Get());
                cp->Set(NVSDK_NGX_Parameter_Depth, lane.center.scratch_depth.resource.Get());
                cp->Set(NVSDK_NGX_Parameter_MotionVectors, lane.center.scratch_mv.resource.Get());
                cp->Set(NVSDK_NGX_Parameter_Output, lane.center.scratch_output.resource.Get());
                cp->Set(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask,
                    use_bias ? lane.center.scratch_bias.resource.Get() : nullptr);
                set_zero_subrects(cp, layout.center_render_w, layout.center_render_h);
                if (meta.is_ray_reconstruction) {
                    common::set_zero_rr_subrects(cp);
                    common::copy_rr_matrices(cp, caller_params,
                        layout.eval_u0, layout.eval_v0, layout.eval_u1, layout.eval_v1,
                        true, lane.center.cropped_view_to_clip);
                }
                copy_eval_scalars(cp, caller_params, 1.0f, 1.0f, 1.0f, 1.0f, lane.center.needs_reset);
                const int cr = ngx->evaluate(list, lane.center.handle, cp, nullptr);
                if (NVSDK_NGX_FAILED(cr)) {
                    set_fallback_status(s, meta.is_ray_reconstruction
                        ? "Fallback: center DLSS RR evaluation failed"
                        : "Fallback: center DLSS evaluation failed");
                    return false;
                }
                lane.center.needs_reset = false;
            }

            // --- Step 4: Evaluate Periphery DLSS (if enabled) ---
            if (run_periph_dlss) {
                if (periph_needs_pack) {
                    lane.periph.scratch_color.transition(list, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    lane.periph.scratch_depth.transition(list, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    lane.periph.scratch_mv.transition(list, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                    if (use_bias) lane.periph.scratch_bias.transition(list, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                }
                lane.periph.scratch_output.transition(list, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

                auto* pp = lane.periph.params;
                pp->Set(NVSDK_NGX_Parameter_Color, periph_needs_pack ? lane.periph.scratch_color.resource.Get() : src_color);
                pp->Set(NVSDK_NGX_Parameter_Depth, periph_needs_pack ? lane.periph.scratch_depth.resource.Get() : src_depth);
                pp->Set(NVSDK_NGX_Parameter_MotionVectors, periph_needs_pack ? lane.periph.scratch_mv.resource.Get() : src_mv);
                pp->Set(NVSDK_NGX_Parameter_Output, lane.periph.scratch_output.resource.Get());
                pp->Set(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask,
                    use_bias ? (periph_needs_pack ? lane.periph.scratch_bias.resource.Get() : src_bias) : nullptr);
                set_zero_subrects(pp, layout.periph_render_w, layout.periph_render_h);
                if (meta.is_ray_reconstruction) {
                    if (!periph_needs_pack) {
                        for (const auto& desc : common::kRrAuxParams) {
                            ID3D12Resource* src_aux = get_or<ID3D12Resource*>(caller_params, desc.resource_key, nullptr);
                            pp->Set(desc.resource_key, src_aux);
                        }
                    }
                    common::set_zero_rr_subrects(pp);
                    common::copy_rr_matrices(pp, caller_params,
                        is_sbs ? (eye_idx == 1 ? 0.5f : 0.0f) : 0.0f, 0.0f,
                        is_sbs ? (eye_idx == 1 ? 1.0f : 0.5f) : 1.0f, 1.0f,
                        is_sbs, lane.periph.cropped_view_to_clip);
                }
                copy_eval_scalars(
                    pp, caller_params,
                    layout.periph_mv_scale_x, layout.periph_mv_scale_y,
                    layout.periph_mv_scale_x, layout.periph_mv_scale_y,
                    lane.periph.needs_reset);
                const int pr = ngx->evaluate(list, lane.periph.handle, pp, nullptr);
                if (NVSDK_NGX_FAILED(pr)) {
                    set_fallback_status(s, meta.is_ray_reconstruction
                        ? "Fallback: periphery DLSS RR evaluation failed"
                        : "Fallback: periphery DLSS evaluation failed");
                    return false;
                }
                lane.periph.needs_reset = false;
            }

            // --- Step 5: Composite center + periphery into game's original Output UAV ---
            lane.center.scratch_output.transition(list, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (run_periph_dlss) {
                lane.periph.scratch_output.transition(list, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }

            list->SetDescriptorHeaps(1, heaps);
            const UINT comp_slice = s.dev_ctx.allocate_slice();
            if (run_periph_dlss) {
                create_tex_srv(dev_out.Get(), lane.periph.scratch_output.resource.Get(), lane.periph.scratch_output.format, s.dev_ctx.cpu_handle(comp_slice, 0));
            } else {
                create_tex_srv(dev_out.Get(), src_color, c_srv_fmt, s.dev_ctx.cpu_handle(comp_slice, 0));
            }
            create_tex_srv(dev_out.Get(), lane.center.scratch_output.resource.Get(), lane.center.scratch_output.format, s.dev_ctx.cpu_handle(comp_slice, 1));
            create_tex_uav(dev_out.Get(), dst_output, o_uav_fmt, s.dev_ctx.cpu_handle(comp_slice, 2));

            CompositeConstants cc{};
            cc.eye_out_origin[0] = layout.eye_output_x;
            cc.eye_out_origin[1] = layout.eye_output_y;
            cc.eye_out_size[0] = layout.eye_output_w;
            cc.eye_out_size[1] = layout.eye_output_h;
            if (run_periph_dlss) {
                const float inv_pw = 1.0f / static_cast<float>(layout.periph_out_w);
                const float inv_ph = 1.0f / static_cast<float>(layout.periph_out_h);
                cc.periph_uv_origin[0] = 0.0f;
                cc.periph_uv_origin[1] = 0.0f;
                cc.periph_uv_extent[0] = 1.0f;
                cc.periph_uv_extent[1] = 1.0f;
                cc.periph_uv_min[0] = 0.5f * inv_pw;
                cc.periph_uv_min[1] = 0.5f * inv_ph;
                cc.periph_uv_max[0] = 1.0f - 0.5f * inv_pw;
                cc.periph_uv_max[1] = 1.0f - 0.5f * inv_ph;
            } else {
                const float inv_cw = 1.0f / static_cast<float>(c_desc.Width);
                const float inv_ch = 1.0f / static_cast<float>(c_desc.Height);
                cc.periph_uv_origin[0] = static_cast<float>(layout.eye_render_x) * inv_cw;
                cc.periph_uv_origin[1] = static_cast<float>(layout.eye_render_y) * inv_ch;
                cc.periph_uv_extent[0] = static_cast<float>(layout.eye_render_w) * inv_cw;
                cc.periph_uv_extent[1] = static_cast<float>(layout.eye_render_h) * inv_ch;
                cc.periph_uv_min[0] = (static_cast<float>(layout.eye_render_x) + 0.5f) * inv_cw;
                cc.periph_uv_min[1] = (static_cast<float>(layout.eye_render_y) + 0.5f) * inv_ch;
                cc.periph_uv_max[0] = (static_cast<float>(layout.eye_render_x + layout.eye_render_w) - 0.5f) * inv_cw;
                cc.periph_uv_max[1] = (static_cast<float>(layout.eye_render_y + layout.eye_render_h) - 0.5f) * inv_ch;
            }
            cc.eval_uv_origin[0] = layout.eval_u0;
            cc.eval_uv_origin[1] = layout.eval_v0;
            cc.eval_uv_inv_size[0] = 1.0f / std::max(1e-5f, layout.eval_u1 - layout.eval_u0);
            cc.eval_uv_inv_size[1] = 1.0f / std::max(1e-5f, layout.eval_v1 - layout.eval_v0);
            cc.disp_bounds[0] = layout.disp_u0;
            cc.disp_bounds[1] = layout.disp_v0;
            cc.disp_bounds[2] = layout.disp_u1;
            cc.disp_bounds[3] = layout.disp_v1;
            cc.feather_uv[0] = layout.feather_u;
            cc.feather_uv[1] = layout.feather_v;
            cc.debug_box = s.config.debug_box ? 1u : 0u;
            cc.elliptical_mask = s.config.elliptical_mask ? 1u : 0u;

            list->SetComputeRootSignature(s.dev_ctx.pipelines.composite_rs.Get());
            list->SetPipelineState(s.dev_ctx.pipelines.composite_pso.Get());
            list->SetComputeRoot32BitConstants(0, sizeof(CompositeConstants) / 4u, &cc, 0);
            list->SetComputeRootDescriptorTable(1, s.dev_ctx.gpu_handle(comp_slice, 0));
            list->SetComputeRootDescriptorTable(2, s.dev_ctx.gpu_handle(comp_slice, 2));
            list->Dispatch((layout.eye_output_w + 7u) / 8u, (layout.eye_output_h + 7u) / 8u, 1u);

            // Update live telemetry on the first pass.
            if (pass == 0) {
                s.eye_width = layout.eye_output_w;
                s.eye_height = layout.eye_output_h;
                s.center_w_px = layout.center_out_w;
                s.center_h_px = layout.center_out_h;
                s.periph_w_px = run_periph_dlss ? layout.periph_out_w : 0u;
                s.periph_h_px = run_periph_dlss ? layout.periph_out_h : 0u;
            }
        }

        // UAV barrier on game's Output so subsequent passes see completed composite writes.
        D3D12_RESOURCE_BARRIER out_uav{};
        out_uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        out_uav.UAV.pResource = dst_output;
        list->ResourceBarrier(1, &out_uav);
        s.dev_ctx.end_timing(list, foveated_timing_token);

        s.active = true;
        s.fallback = false;
        s.last_active_ms = now_ms;
        ++s.foveated_evals;
        s.message.clear();
        if (s.foveated_evals <= 4 || s.foveated_evals % 600 == 0) {
            diag_log(s, "foveated_eval_ok", s.foveated_evals,
                (std::uint64_t(s.center_w_px) << 32) | s.center_h_px,
                (std::uint64_t(s.periph_w_px) << 32) | s.periph_h_px);
        }
        if (s.config.diagnostics && s.baseline_valid && s.foveated_timing_valid &&
            (!s.timing_logged_once || s.foveated_evals % 300 == 0)) {
            s.timing_logged_once = true;
            const auto base_us = static_cast<std::uint64_t>(std::max(0.0f, s.baseline_ms) * 1000.0f);
            const auto fov_us = static_cast<std::uint64_t>(std::max(0.0f, s.foveated_ms) * 1000.0f);
            const auto int_us = static_cast<std::uint64_t>(std::max(0.0f, s.dlss_eval_interval_ms) * 1000.0f);
            diag_log(s, "foveated_timing_us",
                (base_us << 32) | (fov_us & 0xffffffffull),
                (int_us << 32) | ((std::uint64_t(s.baseline_ring_count) & 0xffffull) << 16) | (s.foveated_ring_count & 0xffffull),
                (std::uint64_t(s.timed_render_w_q) << 32) | s.timed_out_w);
        }
        if (s.config.diagnostics && s.xr_diag_logged < 8u) {
            const auto yaw_centideg = [](const std::array<float, 4>& q) -> std::int32_t {
                const double siny = 2.0 * (double(q[3]) * q[1] + double(q[0]) * q[2]);
                const double cosy = 1.0 - 2.0 * (double(q[1]) * q[1] + double(q[2]) * q[2]);
                return static_cast<std::int32_t>(std::lround(std::atan2(siny, cosy) * (18000.0 / 3.141592653589793)));
            };
            const std::uint64_t b_val =
                (static_cast<std::uint64_t>(static_cast<std::uint32_t>(xr_geom.gaze_last_locate_result)) << 32) |
                (xr_geom.gaze_last_location_flags & 0xffffffffull);
            const std::uint64_t c_val = xr_geom.eye_orient_valid
                ? ((static_cast<std::uint64_t>(static_cast<std::uint32_t>(yaw_centideg(xr_geom.eye_orient_view[0]))) << 32) |
                   static_cast<std::uint32_t>(yaw_centideg(xr_geom.eye_orient_view[1])))
                : 0ull;
            const std::uint64_t sig = (static_cast<std::uint64_t>(xr_geom.gaze_diag_flags) << 40) ^ b_val ^ (c_val << 1);
            if (s.xr_diag_logged == 0u || sig != s.last_xr_diag_sig) {
                s.last_xr_diag_sig = sig;
                ++s.xr_diag_logged;
                diag_log(s, "foveated_xr_state", xr_geom.gaze_diag_flags, b_val, c_val);
            }
        }
        if (s.config.diagnostics && s.config.mode == 1 && (s.foveated_evals <= 4 || s.foveated_evals % 300 == 0)) {
            const auto gu_milli = static_cast<std::uint64_t>(std::clamp(s.gaze_u, 0.0f, 1.0f) * 1000.0f);
            const auto gv_milli = static_cast<std::uint64_t>(std::clamp(s.gaze_v, 0.0f, 1.0f) * 1000.0f);
            diag_log(s, "foveated_gaze",
                (std::uint64_t(xr_geom.eye_tracking_supported ? 1u : 0u) << 2) |
                (std::uint64_t(s.eye_tracking_active ? 1u : 0u) << 1) |
                (meta.dlss_focal_valid ? 1u : 0u),
                (gu_milli << 32) | gv_milli,
                (std::uint64_t(preps[0].layout.center_render_x) << 32) | preps[0].layout.center_render_y);
        }
        *out_ngx_result = NVSDK_NGX_Result_Success;
        return true;
    } catch (...) {
        auto& s = engine();
        std::scoped_lock lock(s.mutex);
        set_fallback_status(s, "Fallback: exception inside foveated D3D12 engine");
        return false;
    }
}

int d3d12_begin_baseline_timing(
    ID3D12GraphicsCommandList* list,
    const SourceFeatureInfo* info,
    const NVSDK_NGX_Parameter* caller_params) noexcept {
    try {
        if (!list || !info || !caller_params) return -1;
        auto& s = engine();
        std::scoped_lock lock(s.mutex);
        ID3D12Resource* dst_output = get_or<ID3D12Resource*>(caller_params, NVSDK_NGX_Parameter_Output, nullptr);
        if (!dst_output) return -1;
        ComPtr<ID3D12Device> dev_out;
        if (FAILED(dst_output->GetDevice(IID_PPV_ARGS(&dev_out))) || !dev_out) return -1;
        if (!s.dev_ctx.init(dev_out.Get()) || !s.dev_ctx.timing_ready()) return -1;

        record_dlss_eval_interval(s);
        harvest_engine_timings(s);

        const auto o_desc = dst_output->GetDesc();
        ID3D12Resource* src_color = get_or<ID3D12Resource*>(caller_params, NVSDK_NGX_Parameter_Color, nullptr);
        std::uint32_t render_w = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, 0u);
        std::uint32_t render_h = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, 0u);
        std::uint32_t meta_w = info->width;
        std::uint32_t meta_h = info->height;
        std::uint32_t meta_ow = info->out_width;
        std::uint32_t meta_oh = info->out_height;
        if (const auto it = s.source_features.find(info->handle_id); it != s.source_features.end()) {
            if (!meta_w) meta_w = it->second.width;
            if (!meta_h) meta_h = it->second.height;
            if (!meta_ow) meta_ow = it->second.out_width;
            if (!meta_oh) meta_oh = it->second.out_height;
        }
        if (!render_w) render_w = meta_w ? meta_w : (src_color ? static_cast<std::uint32_t>(src_color->GetDesc().Width) : 0u);
        if (!render_h) render_h = meta_h ? meta_h : (src_color ? static_cast<std::uint32_t>(src_color->GetDesc().Height) : 0u);
        const std::uint32_t out_w = meta_ow ? meta_ow : static_cast<std::uint32_t>(o_desc.Width);
        const std::uint32_t out_h = meta_oh ? meta_oh : static_cast<std::uint32_t>(o_desc.Height);
        if (render_w < 128u || render_h < 128u || out_w < 128u || out_h < 128u) return -1;
        ensure_timing_resolution(s, render_w, render_h, out_w, out_h);

        // Skip cold DLSS history-reset frames during baseline sampling unless calibration is running out of attempts.
        const bool is_reset = get_or<int>(caller_params, NVSDK_NGX_Parameter_Reset, 0) != 0;
        if (is_reset && s.baseline_calibrate_attempts < 16u) return -1;

        const bool calibrating = s.baseline_queued < 8u;
        const bool periodic = (++s.baseline_off_counter % 16u) == 0u;
        if (!calibrating && !periodic) return -1;

        const int token = s.dev_ctx.begin_timing(list, true, render_w & ~15u, render_h & ~15u, out_w, out_h);
        if (token >= 0) ++s.baseline_queued;
        return token;
    } catch (...) {
        return -1;
    }
}

void d3d12_end_baseline_timing(
    ID3D12GraphicsCommandList* list,
    int slot_token) noexcept {
    if (!list || slot_token < 0) return;
    try {
        auto& s = engine();
        std::scoped_lock lock(s.mutex);
        s.dev_ctx.end_timing(list, slot_token);
    } catch (...) {}
}

void d3d12_shutdown() noexcept {
    auto& s = engine();
    std::scoped_lock lock(s.mutex);
    for (auto& [k, lane] : s.lanes) {
        lane.center.retire(s.retired, s.eval_counter);
        lane.periph.retire(s.retired, s.eval_counter);
    }
    s.lanes.clear();
    drain_retired(s, true);
    s.dev_ctx.reset_timing();
    s.dev_ctx = {};
    if (s.log_file) {
        std::fclose(s.log_file);
        s.log_file = nullptr;
    }
}

} // namespace xrfg::foveated
