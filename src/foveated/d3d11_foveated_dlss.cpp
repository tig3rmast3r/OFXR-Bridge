#include "foveated_d3d11_shaders.hpp"
#include "foveated_engine_common.hpp"
#include "foveated_openxr_layer.hpp"

#include "xrfg/foveated_dlss.hpp"
#include "xrfg/foveated_math.hpp"

#include <d3d11.h>
#include <nvsdk_ngx.h>
#include <nvsdk_ngx_defs.h>
#include <nvsdk_ngx_params.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace xrfg::foveated {
namespace {

using Microsoft::WRL::ComPtr;
using namespace xrfg::foveated::common;

constexpr wchar_t kD3D11DiagLogFile[] = L"ofxr_foveated_d3d11.log";
constexpr std::uint32_t kTimingRingSlots = 16;

// ---- Save/restore guard for D3D11 compute state -----------------------------

struct D3D11ComputeStateGuard {
    ID3D11DeviceContext* ctx{};
    ComPtr<ID3D11ComputeShader> cs;
    std::array<ComPtr<ID3D11ClassInstance>, 8> class_insts;
    UINT class_inst_count{8};
    ComPtr<ID3D11Buffer> cb0;
    std::array<ComPtr<ID3D11ShaderResourceView>, 4> srvs;
    std::array<ComPtr<ID3D11UnorderedAccessView>, 4> uavs;
    ComPtr<ID3D11SamplerState> sampler0;

    explicit D3D11ComputeStateGuard(ID3D11DeviceContext* context) noexcept : ctx(context) {
        if (!ctx) return;
        ID3D11ClassInstance* raw_ci[8]{};
        ctx->CSGetShader(cs.GetAddressOf(), raw_ci, &class_inst_count);
        for (UINT i = 0; i < (std::min)(class_inst_count, 8u); ++i) {
            class_insts[i].Attach(raw_ci[i]);
        }
        ctx->CSGetConstantBuffers(0, 1, cb0.GetAddressOf());
        ID3D11ShaderResourceView* raw_srvs[4]{};
        ctx->CSGetShaderResources(0, 4, raw_srvs);
        for (int i = 0; i < 4; ++i) srvs[i].Attach(raw_srvs[i]);
        ID3D11UnorderedAccessView* raw_uavs[4]{};
        ctx->CSGetUnorderedAccessViews(0, 4, raw_uavs);
        for (int i = 0; i < 4; ++i) uavs[i].Attach(raw_uavs[i]);
        ctx->CSGetSamplers(0, 1, sampler0.GetAddressOf());
    }

    ~D3D11ComputeStateGuard() {
        restore();
    }

    void clear_bindings() noexcept {
        if (!ctx) return;
        ID3D11UnorderedAccessView* null_uavs[4]{};
        ID3D11ShaderResourceView* null_srvs[4]{};
        ctx->CSSetUnorderedAccessViews(0, 4, null_uavs, nullptr);
        ctx->CSSetShaderResources(0, 4, null_srvs);
    }

    void restore() noexcept {
        if (!ctx) return;
        clear_bindings();
        ID3D11ClassInstance* raw_ci[8]{};
        const UINT ci_n = (std::min)(class_inst_count, 8u);
        for (UINT i = 0; i < ci_n; ++i) raw_ci[i] = class_insts[i].Get();
        ctx->CSSetShader(cs.Get(), ci_n ? raw_ci : nullptr, ci_n);
        ID3D11Buffer* cb = cb0.Get();
        ctx->CSSetConstantBuffers(0, 1, &cb);
        ID3D11ShaderResourceView* raw_srvs[4]{
            srvs[0].Get(), srvs[1].Get(), srvs[2].Get(), srvs[3].Get()};
        ctx->CSSetShaderResources(0, 4, raw_srvs);
        ID3D11UnorderedAccessView* raw_uavs[4]{
            uavs[0].Get(), uavs[1].Get(), uavs[2].Get(), uavs[3].Get()};
        ctx->CSSetUnorderedAccessViews(0, 4, raw_uavs, nullptr);
        ID3D11SamplerState* samp = sampler0.Get();
        ctx->CSSetSamplers(0, 1, &samp);
        ctx = nullptr;
    }
};

template <class T>
bool upload_cb(ID3D11DeviceContext* ctx, ID3D11Buffer* cb, const T& data) noexcept {
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (FAILED(ctx->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData) {
        return false;
    }
    std::memcpy(mapped.pData, &data, sizeof(T));
    ctx->Unmap(cb, 0);
    return true;
}

// ---- Tracked D3D11 scratch texture ------------------------------------------

struct D3D11ScratchTex {
    ComPtr<ID3D11Texture2D> texture;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
    DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
    std::uint32_t width{};
    std::uint32_t height{};

    bool matches(std::uint32_t w, std::uint32_t h, DXGI_FORMAT fmt) const noexcept {
        return texture && srv && uav && width == w && height == h && format == fmt;
    }

    HRESULT ensure(
        ID3D11Device* device,
        std::uint32_t w,
        std::uint32_t h,
        DXGI_FORMAT fmt,
        std::vector<ComPtr<IUnknown>>& retire_bag) noexcept {
        if (matches(w, h, fmt)) return S_OK;
        retire_into(retire_bag);

        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w;
        desc.Height = h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = fmt;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

        ComPtr<ID3D11Texture2D> tex;
        HRESULT hr = device->CreateTexture2D(&desc, nullptr, tex.GetAddressOf());
        if (FAILED(hr)) return hr;

        D3D11_SHADER_RESOURCE_VIEW_DESC srvd{};
        srvd.Format = fmt;
        srvd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        srvd.Texture2D.MipLevels = 1;
        ComPtr<ID3D11ShaderResourceView> s;
        hr = device->CreateShaderResourceView(tex.Get(), &srvd, s.GetAddressOf());
        if (FAILED(hr)) return hr;

        D3D11_UNORDERED_ACCESS_VIEW_DESC uavd{};
        uavd.Format = fmt;
        uavd.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        ComPtr<ID3D11UnorderedAccessView> u;
        hr = device->CreateUnorderedAccessView(tex.Get(), &uavd, u.GetAddressOf());
        if (FAILED(hr)) return hr;

        texture = std::move(tex);
        srv = std::move(s);
        uav = std::move(u);
        width = w;
        height = h;
        format = fmt;
        return S_OK;
    }

    void retire_into(std::vector<ComPtr<IUnknown>>& bag) noexcept {
        if (srv) bag.push_back(std::move(srv));
        if (uav) bag.push_back(std::move(uav));
        if (texture) bag.push_back(std::move(texture));
        width = 0;
        height = 0;
        format = DXGI_FORMAT_UNKNOWN;
    }
};

// ---- Private D3D11 DLSS Sub-Feature -----------------------------------------

struct D3D11RetiredItem {
    std::uint64_t retire_after_eval{};
    ULONGLONG retire_after_ms{};
    NVSDK_NGX_Handle* ngx_handle{};
    D3D11NgxDispatch::ReleaseFn release_fn{};
    NVSDK_NGX_Parameter* ngx_params{};
    std::vector<ComPtr<IUnknown>> resources;
};

[[nodiscard]] DXGI_FORMAT choose_d3d11_color_scratch_format(DXGI_FORMAT src_fmt) noexcept {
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

struct D3D11SubFeature {
    NVSDK_NGX_Handle* handle{};
    D3D11NgxDispatch::ReleaseFn release_fn{};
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

    D3D11ScratchTex scratch_color;
    D3D11ScratchTex scratch_depth;
    D3D11ScratchTex scratch_mv;
    D3D11ScratchTex scratch_bias;
    D3D11ScratchTex scratch_output;
    std::array<D3D11ScratchTex, kRrAuxCount> scratch_rr_aux;
    float cropped_view_to_clip[16]{};

    bool matches_contract(
        std::uint32_t in_w,
        std::uint32_t in_h,
        std::uint32_t out_w,
        std::uint32_t out_h,
        int flags,
        int perf_quality,
        std::uint32_t preset,
        bool is_rr) const noexcept {
        // Allow DRS render dims <= created_in dims without recreating the feature.
        return handle && params &&
               in_w <= created_in_w && in_h <= created_in_h &&
               in_w >= (created_in_w / 2u) && in_h >= (created_in_h / 2u) &&
               created_out_w == out_w && created_out_h == out_h &&
               created_flags == flags && created_perf_quality == perf_quality &&
               created_preset == preset && created_is_rr == is_rr;
    }

    void retire(std::vector<D3D11RetiredItem>& queue, std::uint64_t current_eval) noexcept {
        bool any_rr = false;
        for (const auto& aux : scratch_rr_aux) {
            if (aux.texture) { any_rr = true; break; }
        }
        if (!handle && !params && !scratch_color.texture && !scratch_depth.texture &&
            !scratch_mv.texture && !scratch_bias.texture && !scratch_output.texture && !any_rr) {
            return;
        }
        D3D11RetiredItem item{};
        item.retire_after_eval = current_eval + kRetireDelayEvals;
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
        queue.push_back(std::move(item));

        handle = nullptr;
        release_fn = nullptr;
        params = nullptr;
        created_in_w = created_in_h = created_out_w = created_out_h = 0;
        created_is_rr = false;
        created_flags = created_perf_quality = 0;
        created_preset = 0;
        needs_reset = true;
    }
};

struct D3D11EyeLane {
    D3D11SubFeature center;
    D3D11SubFeature periph;
    LaneDebounceState debounce;
};

// ---- D3D11 GPU Timestamp Ring -----------------------------------------------

struct D3D11TimingSlot {
    ComPtr<ID3D11Query> disjoint_q;
    ComPtr<ID3D11Query> start_q;
    ComPtr<ID3D11Query> end_q;
    bool in_use{};
    bool ended{};
    bool is_baseline{};
};

struct D3D11DeviceContext {
    ComPtr<ID3D11Device> device;
    FoveatedD3D11Pipelines pipelines;
    std::array<D3D11TimingSlot, kTimingRingSlots> timing_slots{};
    std::uint32_t timing_cursor{};
    bool timing_initialized{};

    [[nodiscard]] bool timing_ready() const noexcept { return timing_initialized; }

    bool ensure(ID3D11Device* dev) noexcept {
        if (device && device.Get() == dev && pipelines.valid()) return true;
        reset();
        if (!dev) return false;
        device = dev;
        if (FAILED(create_foveated_d3d11_pipelines(dev, pipelines))) {
            reset();
            return false;
        }

        // Create optional GPU timestamp query ring (non-fatal if unsupported).
        D3D11_QUERY_DESC dq{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
        D3D11_QUERY_DESC tq{D3D11_QUERY_TIMESTAMP, 0};
        bool ok = true;
        for (auto& slot : timing_slots) {
            if (FAILED(dev->CreateQuery(&dq, slot.disjoint_q.GetAddressOf())) ||
                FAILED(dev->CreateQuery(&tq, slot.start_q.GetAddressOf())) ||
                FAILED(dev->CreateQuery(&tq, slot.end_q.GetAddressOf()))) {
                ok = false;
                break;
            }
        }
        if (!ok) {
            for (auto& slot : timing_slots) slot = {};
        }
        timing_initialized = ok;
        return true;
    }

    int begin_timing(ID3D11DeviceContext* ctx, bool is_baseline) noexcept {
        if (!timing_initialized || !ctx || ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
            return -1;
        }
        for (std::uint32_t i = 0; i < kTimingRingSlots; ++i) {
            const std::uint32_t idx = (timing_cursor + i) % kTimingRingSlots;
            auto& slot = timing_slots[idx];
            if (!slot.in_use) {
                slot.in_use = true;
                slot.ended = false;
                slot.is_baseline = is_baseline;
                timing_cursor = (idx + 1u) % kTimingRingSlots;
                ctx->Begin(slot.disjoint_q.Get());
                ctx->End(slot.start_q.Get());
                return static_cast<int>(idx);
            }
        }
        return -1;
    }

    void end_timing(ID3D11DeviceContext* ctx, int token) noexcept {
        if (!timing_initialized || !ctx || token < 0 ||
            token >= static_cast<int>(kTimingRingSlots)) {
            return;
        }
        auto& slot = timing_slots[static_cast<std::size_t>(token)];
        if (!slot.in_use || slot.ended) return;
        ctx->End(slot.end_q.Get());
        ctx->End(slot.disjoint_q.Get());
        slot.ended = true;
    }

    void harvest(ID3D11DeviceContext* ctx, P25TimingTracker& tracker) noexcept {
        if (!timing_initialized || !ctx || ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) {
            return;
        }
        for (auto& slot : timing_slots) {
            if (!slot.in_use || !slot.ended) continue;
            D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disj{};
            const HRESULT hr_d = ctx->GetData(
                slot.disjoint_q.Get(), &disj, sizeof(disj), D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (hr_d == S_FALSE) continue;
            if (hr_d != S_OK) {
                slot.in_use = false;
                slot.ended = false;
                continue;
            }
            UINT64 t0 = 0, t1 = 0;
            const HRESULT hr_0 = ctx->GetData(
                slot.start_q.Get(), &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH);
            const HRESULT hr_1 = ctx->GetData(
                slot.end_q.Get(), &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (hr_0 == S_FALSE || hr_1 == S_FALSE) continue;
            slot.in_use = false;
            slot.ended = false;
            if (hr_0 == S_OK && hr_1 == S_OK && !disj.Disjoint && disj.Frequency > 0 && t1 > t0) {
                const float ms = static_cast<float>(
                    static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(disj.Frequency));
                tracker.push_sample(slot.is_baseline, ms);
            }
        }
    }

    void reset() noexcept {
        for (auto& slot : timing_slots) slot = {};
        timing_initialized = false;
        timing_cursor = 0;
        pipelines = {};
        device.Reset();
    }
};

// ---- Engine State -----------------------------------------------------------

struct D3D11EngineState {
    std::mutex mutex;
    RuntimeConfig config{};
    NgxParamApi ngx_params{
        "NVSDK_NGX_D3D11_GetCapabilityParameters",
        "NVSDK_NGX_D3D11_AllocateParameters",
        "NVSDK_NGX_D3D11_DestroyParameters"};
    D3D11DeviceContext dev_ctx;

    std::unordered_map<std::uint32_t, SourceFeatureInfo> source_features;
    std::unordered_map<std::uint64_t, D3D11EyeLane> lanes;
    std::unordered_map<std::uint32_t, common::HandleEyeBinding> handle_eye_assignment;
    int next_auto_eye{};
    std::uint32_t last_eye_assign_out_w{};
    std::uint32_t last_eye_assign_out_h{};
    bool sbs_input_atlas_seen{};
    std::vector<D3D11RetiredItem> retired;
    std::uint64_t eval_counter{};

    bool driver_override_checked{};
    bool driver_override{};

    P25TimingTracker timing;
    std::uint32_t passes_per_frame{1u};

    // Telemetry snapshot
    bool active{};
    bool fallback{};
    bool eye_tracking_active{};
    float gaze_u{0.5f};
    float gaze_v{0.5f};
    std::uint32_t eye_width{};
    std::uint32_t eye_height{};
    std::uint32_t center_width_px{};
    std::uint32_t center_height_px{};
    std::uint32_t periph_width_px{};
    std::uint32_t periph_height_px{};
    std::string message;

    FoveatedDiagLog diag;
};

D3D11EngineState& engine() {
    static auto* s = new D3D11EngineState();
    return *s;
}

void collect_retired(D3D11EngineState& s, bool force_all = false) noexcept {
    const ULONGLONG now_ms = GetTickCount64();
    auto it = s.retired.begin();
    while (it != s.retired.end()) {
        const bool time_ready = it->retire_after_ms != 0 && now_ms >= it->retire_after_ms;
        if (force_all || s.eval_counter >= it->retire_after_eval || time_ready) {
            if (it->ngx_handle && it->release_fn) {
                static_cast<void>(it->release_fn(it->ngx_handle));
            }
            if (it->ngx_params) {
                s.ngx_params.release(it->ngx_params);
            }
            it->resources.clear();
            it = s.retired.erase(it);
        } else {
            ++it;
        }
    }
}

void set_fallback_status(D3D11EngineState& s, const char* reason) noexcept {
    s.fallback = true;
    s.active = false;
    s.message = reason ? reason : "Fallback to original D3D11 DLSS";
    s.diag.log(kD3D11DiagLogFile, "fallback", s.eval_counter);
}

bool ensure_subfeature(
    D3D11EngineState& s,
    ID3D11Device* dev,
    ID3D11DeviceContext* ctx,
    const D3D11NgxDispatch& ngx,
    D3D11SubFeature& sub,
    std::uint32_t in_w,
    std::uint32_t in_h,
    std::uint32_t out_w,
    std::uint32_t out_h,
    int flags,
    int perf_quality,
    std::uint32_t ngx_preset,
    bool need_input_scratch,
    bool mv_low_res,
    DXGI_FORMAT color_scratch_fmt,
    DXGI_FORMAT output_scratch_fmt,
    DXGI_FORMAT mv_scratch_fmt,
    bool need_bias_scratch,
    const SourceFeatureInfo& meta,
    bool* out_created = nullptr) noexcept {
    if (!sub.matches_contract(in_w, in_h, out_w, out_h, flags, perf_quality, ngx_preset, meta.is_ray_reconstruction)) {
        if (out_created) *out_created = true;
        sub.retire(s.retired, s.eval_counter);

        NVSDK_NGX_Parameter* params = s.ngx_params.allocate();
        if (!params) return false;

        params->Set(NVSDK_NGX_Parameter_Width, in_w);
        params->Set(NVSDK_NGX_Parameter_Height, in_h);
        params->Set(NVSDK_NGX_Parameter_OutWidth, out_w);
        params->Set(NVSDK_NGX_Parameter_OutHeight, out_h);
        params->Set(NVSDK_NGX_Parameter_PerfQualityValue, perf_quality);
        params->Set(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, flags);
        params->Set(NVSDK_NGX_Parameter_DLSS_Enable_Output_Subrects, 0);
        if (meta.is_ray_reconstruction) {
            copy_rr_create_params(params, meta);
            apply_rr_preset_hints(params, ngx_preset);
        } else {
            apply_preset_hints(params, ngx_preset);
        }

        NVSDK_NGX_Handle* created = nullptr;
        const int feat_type = meta.is_ray_reconstruction
            ? static_cast<int>(NVSDK_NGX_Feature_RayReconstruction)
            : static_cast<int>(NVSDK_NGX_Feature_SuperSampling);
        const int res = ngx.create(ctx, feat_type, params, &created);
        if (NVSDK_NGX_FAILED(res) || !created) {
            s.diag.log(kD3D11DiagLogFile, "subfeature_create_failed", static_cast<std::uint32_t>(res),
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
        s.diag.log(kD3D11DiagLogFile, "subfeature_created", ngx_preset,
            (std::uint64_t(in_w) << 32) | in_h, (std::uint64_t(out_w) << 32) | out_h);
    }

    std::vector<ComPtr<IUnknown>> retire_bag;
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
        D3D11RetiredItem item{};
        item.retire_after_eval = s.eval_counter + kRetireDelayEvals;
        item.retire_after_ms = GetTickCount64() + 500u;
        item.resources = std::move(retire_bag);
        s.retired.push_back(std::move(item));
    }
    return true;
}

bool create_temp_srv(
    ID3D11Device* dev,
    ID3D11Texture2D* tex,
    DXGI_FORMAT fmt,
    ComPtr<ID3D11ShaderResourceView>& out) noexcept {
    D3D11_SHADER_RESOURCE_VIEW_DESC d{};
    d.Format = fmt;
    d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    d.Texture2D.MostDetailedMip = 0;
    d.Texture2D.MipLevels = 1;
    return SUCCEEDED(dev->CreateShaderResourceView(tex, &d, out.GetAddressOf()));
}

bool create_temp_uav(
    ID3D11Device* dev,
    ID3D11Texture2D* tex,
    DXGI_FORMAT fmt,
    ComPtr<ID3D11UnorderedAccessView>& out) noexcept {
    D3D11_UNORDERED_ACCESS_VIEW_DESC d{};
    d.Format = fmt;
    d.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
    d.Texture2D.MipSlice = 0;
    return SUCCEEDED(dev->CreateUnorderedAccessView(tex, &d, out.GetAddressOf()));
}

bool dispatch_pack_pass(
    ID3D11DeviceContext* ctx,
    const FoveatedD3D11Pipelines& p,
    ID3D11ComputeShader* cs,
    const PackConstants& constants,
    ID3D11ShaderResourceView* c_srv,
    ID3D11ShaderResourceView* d_srv,
    ID3D11ShaderResourceView* m_srv,
    ID3D11ShaderResourceView* b_srv,
    ID3D11UnorderedAccessView* dst_c_uav,
    ID3D11UnorderedAccessView* dst_d_uav,
    ID3D11UnorderedAccessView* dst_m_uav,
    ID3D11UnorderedAccessView* dst_b_uav) noexcept {
    if (!upload_cb(ctx, p.pack_cb.Get(), constants)) return false;

    ID3D11UnorderedAccessView* null_uavs[4]{};
    ID3D11ShaderResourceView* null_srvs[4]{};
    ctx->CSSetUnorderedAccessViews(0, 4, null_uavs, nullptr);
    ctx->CSSetShaderResources(0, 4, null_srvs);

    ctx->CSSetShader(cs, nullptr, 0);
    ID3D11Buffer* cb = p.pack_cb.Get();
    ctx->CSSetConstantBuffers(0, 1, &cb);
    ID3D11SamplerState* samp = p.linear_clamp_sampler.Get();
    ctx->CSSetSamplers(0, 1, &samp);

    ID3D11ShaderResourceView* srvs[4]{c_srv, d_srv, m_srv, b_srv};
    ID3D11UnorderedAccessView* uavs[4]{dst_c_uav, dst_d_uav, dst_m_uav, dst_b_uav};
    ctx->CSSetShaderResources(0, 4, srvs);
    ctx->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);

    const UINT gx = (constants.dst_size[0] + 7u) / 8u;
    const UINT gy = (constants.dst_size[1] + 7u) / 8u;
    ctx->Dispatch(gx, gy, 1);

    ctx->CSSetUnorderedAccessViews(0, 4, null_uavs, nullptr);
    ctx->CSSetShaderResources(0, 4, null_srvs);
    return true;
}

bool dispatch_composite_pass(
    ID3D11DeviceContext* ctx,
    const FoveatedD3D11Pipelines& p,
    const CompositeConstants& constants,
    ID3D11ShaderResourceView* periph_srv,
    ID3D11ShaderResourceView* center_srv,
    ID3D11UnorderedAccessView* out_uav) noexcept {
    if (!upload_cb(ctx, p.composite_cb.Get(), constants)) return false;

    ID3D11UnorderedAccessView* null_uavs[4]{};
    ID3D11ShaderResourceView* null_srvs[4]{};
    ctx->CSSetUnorderedAccessViews(0, 4, null_uavs, nullptr);
    ctx->CSSetShaderResources(0, 4, null_srvs);

    ctx->CSSetShader(p.composite_cs.Get(), nullptr, 0);
    ID3D11Buffer* cb = p.composite_cb.Get();
    ctx->CSSetConstantBuffers(0, 1, &cb);
    ID3D11SamplerState* samp = p.linear_clamp_sampler.Get();
    ctx->CSSetSamplers(0, 1, &samp);

    ID3D11ShaderResourceView* srvs[2]{periph_srv, center_srv};
    ctx->CSSetShaderResources(0, 2, srvs);
    ctx->CSSetUnorderedAccessViews(0, 1, &out_uav, nullptr);

    const UINT gx = (constants.eye_out_size[0] + 7u) / 8u;
    const UINT gy = (constants.eye_out_size[1] + 7u) / 8u;
    ctx->Dispatch(gx, gy, 1);

    ctx->CSSetUnorderedAccessViews(0, 4, null_uavs, nullptr);
    ctx->CSSetShaderResources(0, 4, null_srvs);
    return true;
}

} // namespace

void d3d11_configure(const RuntimeConfig* config) noexcept {
    if (!config || config->size < sizeof(RuntimeConfig)) return;
    try {
        auto& s = engine();
        std::scoped_lock lock(s.mutex);
        const bool was_enabled = s.config.enabled;
        const bool mode_changed = (s.config.mode != config->mode) || (s.config.swap_eyes != config->swap_eyes);
        const bool diag_changed = (s.config.diagnostics != config->diagnostics);
        s.config = *config;
        s.diag.enabled = config->diagnostics;
        if (diag_changed && !config->diagnostics) {
            s.diag.close();
        }
        if (was_enabled && !config->enabled) {
            s.active = false;
            s.fallback = false;
            s.eye_tracking_active = false;
            s.message.clear();
            for (auto& [k, lane] : s.lanes) {
                lane.center.retire(s.retired, s.eval_counter);
                lane.periph.retire(s.retired, s.eval_counter);
            }
            s.lanes.clear();
        } else if (mode_changed) {
            for (auto& [k, lane] : s.lanes) {
                lane.debounce.gaze_filter = GazeFilterState{};
                lane.debounce.has_prev_layout = false;
            }
        }
    } catch (...) {
    }
}

void d3d11_query_status(RuntimeTelemetry* out) noexcept {
    if (!out || out->size < sizeof(RuntimeTelemetry)) return;
    try {
        auto& s = engine();
        std::scoped_lock lock(s.mutex);
        if (!s.retired.empty()) collect_retired(s, false);
        out->layer_loaded = true;
        out->active = s.active;
        out->fallback = s.fallback;
        out->driver_override = s.driver_override;
        out->eye_tracking_active = s.eye_tracking_active;
        out->gaze_u = s.gaze_u;
        out->gaze_v = s.gaze_v;
        out->eye_width = s.eye_width;
        out->eye_height = s.eye_height;
        out->center_width_px = s.center_width_px;
        out->center_height_px = s.center_height_px;
        out->periph_width_px = s.periph_width_px;
        out->periph_height_px = s.periph_height_px;
        out->evaluations = s.eval_counter;
        out->baseline_valid = s.timing.baseline_valid;
        out->gpu_timing_valid = s.timing.baseline_valid && s.timing.foveated_valid;
        out->dlss_baseline_ms = s.timing.baseline_ms;
        out->dlss_foveated_ms = s.timing.foveated_ms;
        out->passes_per_frame = s.passes_per_frame;
        out->dlss_eval_interval_ms = s.timing.eval_interval_ms;
        std::memset(out->message, 0, sizeof(out->message));
        if (!s.message.empty()) {
            std::strncpy(out->message, s.message.c_str(), sizeof(out->message) - 1);
        }
    } catch (...) {
    }
}

void d3d11_on_create(const SourceFeatureInfo* info) noexcept {
    if (!info || info->handle_id == 0) return;
    try {
        auto& s = engine();
        std::scoped_lock lock(s.mutex);
        s.source_features[info->handle_id] = *info;
        s.diag.log(kD3D11DiagLogFile, "on_create", info->handle_id,
            (std::uint64_t(info->width) << 32) | info->height,
            (std::uint64_t(info->out_width) << 32) | info->out_height);
    } catch (...) {
    }
}

void d3d11_on_release(std::uint32_t handle_id) noexcept {
    if (handle_id == 0) return;
    try {
        auto& s = engine();
        std::scoped_lock lock(s.mutex);
        s.source_features.erase(handle_id);
        s.handle_eye_assignment.erase(handle_id);
        for (int eye = 0; eye < 2; ++eye) {
            const std::uint64_t key = (static_cast<std::uint64_t>(handle_id) << 2) | static_cast<std::uint64_t>(eye);
            if (const auto it = s.lanes.find(key); it != s.lanes.end()) {
                it->second.center.retire(s.retired, s.eval_counter);
                it->second.periph.retire(s.retired, s.eval_counter);
                s.lanes.erase(it);
            }
        }
        s.diag.log(kD3D11DiagLogFile, "on_release", handle_id);
    } catch (...) {
    }
}

int d3d11_begin_baseline_timing(
    ID3D11DeviceContext* context,
    const SourceFeatureInfo* info,
    const NVSDK_NGX_Parameter* caller_params) noexcept {
    if (!context || !caller_params) return -1;
    try {
        auto& s = engine();
        std::scoped_lock lock(s.mutex);
        ComPtr<ID3D11Device> dev;
        context->GetDevice(dev.GetAddressOf());
        if (!dev) return -1;
        if (!s.dev_ctx.ensure(dev.Get()) || !s.dev_ctx.timing_ready()) return -1;

        s.timing.record_eval_interval();
        s.dev_ctx.harvest(context, s.timing);

        ID3D11Resource* color_res = get_or<ID3D11Resource*>(caller_params, NVSDK_NGX_Parameter_Color, nullptr);
        ID3D11Resource* out_res = get_or<ID3D11Resource*>(caller_params, NVSDK_NGX_Parameter_Output, nullptr);
        ComPtr<ID3D11Texture2D> color_tex, out_tex;
        if (!color_res || !out_res ||
            FAILED(color_res->QueryInterface(IID_PPV_ARGS(color_tex.GetAddressOf()))) ||
            FAILED(out_res->QueryInterface(IID_PPV_ARGS(out_tex.GetAddressOf())))) {
            return -1;
        }
        D3D11_TEXTURE2D_DESC c_desc{}, o_desc{};
        color_tex->GetDesc(&c_desc);
        out_tex->GetDesc(&o_desc);

        std::uint32_t render_w = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, 0u);
        std::uint32_t render_h = get_or<std::uint32_t>(caller_params, NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, 0u);
        if (!render_w) render_w = (info && info->width) ? info->width : c_desc.Width;
        if (!render_h) render_h = (info && info->height) ? info->height : c_desc.Height;
        const std::uint32_t out_w = (info && info->out_width) ? info->out_width : o_desc.Width;
        const std::uint32_t out_h = (info && info->out_height) ? info->out_height : o_desc.Height;

        s.timing.ensure_resolution(render_w, render_h, out_w, out_h);
        const bool is_sbs = (out_w >= out_h * 2u) && ((out_w % 2u) == 0u) &&
                            (render_w >= render_h * 2u) && ((render_w % 2u) == 0u);
        s.passes_per_frame = ((info && info->luke_detected) || is_sbs) ? 1u : 2u;

        const int tok = s.dev_ctx.begin_timing(context, true);
        if (tok >= 0) ++s.timing.baseline_queued;
        return tok;
    } catch (...) {
        return -1;
    }
}

void d3d11_end_baseline_timing(
    ID3D11DeviceContext* context,
    int slot_token) noexcept {
    if (!context || slot_token < 0) return;
    try {
        auto& s = engine();
        std::scoped_lock lock(s.mutex);
        s.dev_ctx.end_timing(context, slot_token);
    } catch (...) {
    }
}

bool d3d11_evaluate(
    ID3D11DeviceContext* context,
    const SourceFeatureInfo* info,
    const NVSDK_NGX_Parameter* caller_params,
    const D3D11NgxDispatch* ngx,
    int* out_ngx_result) noexcept {
    if (!context || !caller_params || !ngx || !ngx->create || !ngx->evaluate || !ngx->release) {
        return false;
    }
    try {
        auto& s = engine();
        std::scoped_lock lock(s.mutex);
        if (!s.retired.empty()) collect_retired(s, false);
        if (!s.config.enabled) {
            s.active = false;
            return false;
        }
        ++s.eval_counter;
        collect_retired(s, false);

        if (!s.driver_override_checked) {
            s.driver_override_checked = true;
            s.driver_override = detect_driver_dlss_sr_override_cached();
        }

        ComPtr<ID3D11Device> dev;
        context->GetDevice(dev.GetAddressOf());
        if (!dev || !s.dev_ctx.ensure(dev.Get())) {
            set_fallback_status(s, "Fallback: D3D11 compute pipeline init failed");
            return false;
        }
        if (!s.ngx_params.resolve()) {
            set_fallback_status(s, "Fallback: _nvngx D3D11 parameter allocator unavailable");
            return false;
        }

        // Merge cached creation metadata with per-eval metadata.
        SourceFeatureInfo meta{};
        if (info) meta = *info;
        if (meta.handle_id != 0) {
            if (const auto it = s.source_features.find(meta.handle_id); it != s.source_features.end()) {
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
        }
        if (meta.is_ray_reconstruction &&
            get_or<ID3D11Resource*>(caller_params, NVSDK_NGX_Parameter_DLSSD_OutputAlpha, nullptr) != nullptr) {
            set_fallback_status(s, "Fallback: D3D11 RR OutputAlpha pass not foveated");
            return false;
        }

        ID3D11Resource* color_res = get_or<ID3D11Resource*>(caller_params, NVSDK_NGX_Parameter_Color, nullptr);
        ID3D11Resource* depth_res = get_or<ID3D11Resource*>(caller_params, NVSDK_NGX_Parameter_Depth, nullptr);
        ID3D11Resource* mv_res = get_or<ID3D11Resource*>(caller_params, NVSDK_NGX_Parameter_MotionVectors, nullptr);
        ID3D11Resource* out_res = get_or<ID3D11Resource*>(caller_params, NVSDK_NGX_Parameter_Output, nullptr);
        ID3D11Resource* bias_res = get_or<ID3D11Resource*>(caller_params, NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask, nullptr);
        if (!color_res || !depth_res || !mv_res || !out_res) {
            set_fallback_status(s, "Fallback: missing D3D11 Color/Depth/MV/Output resource");
            return false;
        }

        ComPtr<ID3D11Texture2D> color_tex, depth_tex, mv_tex, out_tex, bias_tex;
        if (FAILED(color_res->QueryInterface(IID_PPV_ARGS(color_tex.GetAddressOf()))) ||
            FAILED(depth_res->QueryInterface(IID_PPV_ARGS(depth_tex.GetAddressOf()))) ||
            FAILED(mv_res->QueryInterface(IID_PPV_ARGS(mv_tex.GetAddressOf()))) ||
            FAILED(out_res->QueryInterface(IID_PPV_ARGS(out_tex.GetAddressOf())))) {
            set_fallback_status(s, "Fallback: non-2D D3D11 DLSS texture");
            return false;
        }
        if (bias_res) {
            if (FAILED(bias_res->QueryInterface(IID_PPV_ARGS(bias_tex.GetAddressOf())))) {
                bias_tex.Reset();
            }
        }

        D3D11_TEXTURE2D_DESC c_desc{}, d_desc{}, m_desc{}, o_desc{}, b_desc{};
        color_tex->GetDesc(&c_desc);
        depth_tex->GetDesc(&d_desc);
        mv_tex->GetDesc(&m_desc);
        out_tex->GetDesc(&o_desc);
        if (bias_tex) bias_tex->GetDesc(&b_desc);

        if (c_desc.SampleDesc.Count > 1 || d_desc.SampleDesc.Count > 1 ||
            m_desc.SampleDesc.Count > 1 || o_desc.SampleDesc.Count > 1 ||
            (c_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0 ||
            (d_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0 ||
            (m_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) == 0 ||
            (o_desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) == 0) {
            set_fallback_status(s, "Fallback: incompatible D3D11 texture bind flags or MSAA");
            return false;
        }

        const DXGI_FORMAT c_srv_fmt = srv_format_for_color(c_desc.Format);
        const DXGI_FORMAT d_srv_fmt = srv_format_for_depth(d_desc.Format);
        const DXGI_FORMAT m_srv_fmt = srv_format_for_mv(m_desc.Format);
        const DXGI_FORMAT o_uav_fmt = uav_format_for_output(o_desc.Format);
        const DXGI_FORMAT b_srv_fmt = (bias_tex && (b_desc.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0)
            ? srv_format_for_bias(b_desc.Format)
            : DXGI_FORMAT_UNKNOWN;
        const bool has_bias = (bias_tex != nullptr && b_srv_fmt != DXGI_FORMAT_UNKNOWN);

        if (c_srv_fmt == DXGI_FORMAT_UNKNOWN || d_srv_fmt == DXGI_FORMAT_UNKNOWN ||
            m_srv_fmt == DXGI_FORMAT_UNKNOWN || o_uav_fmt == DXGI_FORMAT_UNKNOWN) {
            if (!s.fallback || s.message != "Fallback: unsupported D3D11 DLSS input/output DXGI format") {
                s.diag.log(kD3D11DiagLogFile, "unsupported_formats",
                    (static_cast<std::uint64_t>(c_desc.Format) << 32) | static_cast<std::uint64_t>(d_desc.Format),
                    (static_cast<std::uint64_t>(m_desc.Format) << 32) | static_cast<std::uint64_t>(o_desc.Format),
                    0u);
            }
            set_fallback_status(s, "Fallback: unsupported D3D11 DLSS input/output DXGI format");
            return false;
        }
        const DXGI_FORMAT mv_scratch_fmt =
            (m_srv_fmt == DXGI_FORMAT_R32G32_FLOAT || m_srv_fmt == DXGI_FORMAT_R32G32B32A32_FLOAT ||
             m_srv_fmt == DXGI_FORMAT_R16G16_SNORM || m_srv_fmt == DXGI_FORMAT_R16G16_UNORM ||
             m_srv_fmt == DXGI_FORMAT_R16G16B16A16_SNORM || m_srv_fmt == DXGI_FORMAT_R16G16B16A16_UNORM)
                ? DXGI_FORMAT_R32G32_FLOAT
                : DXGI_FORMAT_R16G16_FLOAT;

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
        if (!render_w) render_w = meta.width ? meta.width : c_desc.Width;
        if (!render_h) render_h = meta.height ? meta.height : c_desc.Height;

        const std::uint32_t out_w = meta.out_width ? meta.out_width : o_desc.Width;
        const std::uint32_t out_h = meta.out_height ? meta.out_height : o_desc.Height;

        if (c_sub_x + render_w > c_desc.Width || c_sub_y + render_h > c_desc.Height ||
            o_sub_x + out_w > o_desc.Width || o_sub_y + out_h > o_desc.Height ||
            render_w < 128u || render_h < 128u || out_w < 128u || out_h < 128u) {
            set_fallback_status(s, "Fallback: D3D11 DLSS dimensions out of supported range");
            return false;
        }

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
        const bool mv_low_res = (create_flags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) != 0;

        int single_eye_slot = 0;
        if (!is_sbs) {
            if (out_w != s.last_eye_assign_out_w || out_h != s.last_eye_assign_out_h) {
                s.last_eye_assign_out_w = out_w;
                s.last_eye_assign_out_h = out_h;
                s.next_auto_eye = 0;
                s.sbs_input_atlas_seen = false;
            }
            const bool is_right_subrect = subrects_indicate_right_eye(
                o_sub_x, out_w, c_sub_x, render_w, d_sub_x, m_sub_x, mv_low_res ? render_w : out_w);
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
                if (was_auto_only && binding.last_eye != single_eye_slot) {
                    const std::uint64_t old_key =
                        (static_cast<std::uint64_t>(meta.handle_id) << 2) | static_cast<std::uint64_t>(binding.last_eye);
                    const std::uint64_t new_key =
                        (static_cast<std::uint64_t>(meta.handle_id) << 2) | static_cast<std::uint64_t>(single_eye_slot);
                    if (s.lanes.find(new_key) == s.lanes.end()) {
                        if (auto lit = s.lanes.find(old_key); lit != s.lanes.end()) {
                            D3D11EyeLane moved = std::move(lit->second);
                            moved.debounce.has_prev_layout = false;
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
                const std::uint8_t bit = static_cast<std::uint8_t>(1u << single_eye_slot);
                if ((binding.logged_mask & bit) == 0u) {
                    binding.logged_mask |= bit;
                    s.diag.log(kD3D11DiagLogFile, "eye_hint_bound", meta.handle_id,
                        static_cast<std::uint64_t>(single_eye_slot), bind_source);
                }
            } else {
                auto it = s.handle_eye_assignment.find(meta.handle_id);
                if (it == s.handle_eye_assignment.end()) {
                    single_eye_slot = common::pick_auto_eye_slot(
                        s.handle_eye_assignment, meta.handle_id, out_w, out_h, s.next_auto_eye);
                    s.handle_eye_assignment[meta.handle_id] =
                        common::HandleEyeBinding{single_eye_slot, false, 0u, out_w, out_h};
                    s.diag.log(kD3D11DiagLogFile, "eye_hint_bound", meta.handle_id,
                        static_cast<std::uint64_t>(single_eye_slot), 0u);
                } else {
                    it->second.out_w = out_w;
                    it->second.out_h = out_h;
                    single_eye_slot = it->second.last_eye;
                }
            }
        }
        const float mv_scale_x = get_or<float>(caller_params, NVSDK_NGX_Parameter_MV_Scale_X, 1.0f);
        const float mv_scale_y = get_or<float>(caller_params, NVSDK_NGX_Parameter_MV_Scale_Y, 1.0f);

        const ULONGLONG now_ms = GetTickCount64();
        s.timing.record_eval_interval();
        s.dev_ctx.harvest(context, s.timing);
        s.timing.ensure_resolution(render_w, render_h, out_w, out_h);
        s.passes_per_frame = (meta.luke_detected || is_sbs) ? 1u : 2u;

        // Auto-calibrate 8 baseline frames on first enable or resolution change.
        if (s.dev_ctx.timing_ready() && context->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE &&
            !s.timing.baseline_valid &&
            s.timing.baseline_queued < 8u && s.timing.baseline_calibrate_attempts < 20u) {
            ++s.timing.baseline_calibrate_attempts;
            s.fallback = false;
            s.message = "Measuring baseline D3D11 DLSS GPU time...";
            return false;
        }

        // Create temporary views for the game's textures (released cleanly on function exit).
        ComPtr<ID3D11ShaderResourceView> game_c_srv, game_d_srv, game_m_srv, game_b_srv;
        ComPtr<ID3D11UnorderedAccessView> game_o_uav;
        if (!create_temp_srv(dev.Get(), color_tex.Get(), c_srv_fmt, game_c_srv) ||
            !create_temp_srv(dev.Get(), depth_tex.Get(), d_srv_fmt, game_d_srv) ||
            !create_temp_srv(dev.Get(), mv_tex.Get(), m_srv_fmt, game_m_srv) ||
            !create_temp_uav(dev.Get(), out_tex.Get(), o_uav_fmt, game_o_uav)) {
            set_fallback_status(s, "Fallback: failed to create D3D11 views for game DLSS textures");
            return false;
        }
        if (has_bias && !create_temp_srv(dev.Get(), bias_tex.Get(), b_srv_fmt, game_b_srv)) {
            game_b_srv.Reset();
        }
        const bool use_bias = (has_bias && game_b_srv != nullptr);

        struct EyePassPrep {
            int eye_idx{};
            D3D11EyeLane* lane{};
            ResolvedEyePlan plan{};
            bool run_periph_dlss{};
            bool periph_needs_pack{};
        };
        EyePassPrep preps[2]{};
        bool any_created_or_reset = (get_or<int>(caller_params, NVSDK_NGX_Parameter_Reset, 0) != 0);

        // Phase A: resolve geometry & ensure sub-features BEFORE GPU timer starts.
        for (int pass = 0; pass < eye_count; ++pass) {
            const int eye_idx = is_sbs ? pass : single_eye_slot;
            const std::uint64_t lane_key =
                (static_cast<std::uint64_t>(meta.handle_id) << 2) | static_cast<std::uint64_t>(eye_idx);
            D3D11EyeLane& lane = s.lanes[lane_key];

            const bool caller_reset = (get_or<int>(caller_params, NVSDK_NGX_Parameter_Reset, 0) != 0);
            ResolvedEyePlan plan = resolve_eye_plan(
                lane.debounce, s.config, meta, xr_geom,
                c_sub_x, c_sub_y, render_w, render_h,
                o_sub_x, o_sub_y, out_w, out_h,
                eye_idx, eye_count,
                mv_scale_x, mv_scale_y,
                caller_reset || lane.center.needs_reset, now_ms);
            if (plan.committed_rebuilt) s.timing.reset_foveated();
            if (!plan.layout.valid) {
                set_fallback_status(s, "Fallback: invalid D3D11 foveated crop geometry");
                return false;
            }
            if (pass == 0) {
                s.eye_tracking_active = plan.eye_tracking_active;
                s.gaze_u = plan.gaze_u;
                s.gaze_v = plan.gaze_v;
            }

            const std::uint32_t center_ngx_preset = meta.is_ray_reconstruction
                ? rr_center_preset_to_ngx(lane.debounce.committed_center_preset)
                : center_preset_to_ngx(lane.debounce.committed_center_preset);
            const std::uint32_t periph_ngx_preset = meta.is_ray_reconstruction
                ? rr_periphery_preset_to_ngx(lane.debounce.committed_periph_preset)
                : periphery_preset_to_ngx(lane.debounce.committed_periph_preset);
            const bool run_periph_dlss = (lane.debounce.committed_periph_preset > 0);
            const bool periph_needs_pack =
                run_periph_dlss &&
                (lane.debounce.committed_periph_scale < 100 || is_sbs ||
                 c_sub_x != 0u || c_sub_y != 0u || d_sub_x != 0u || d_sub_y != 0u ||
                 m_sub_x != 0u || m_sub_y != 0u);

            const DXGI_FORMAT color_scratch_fmt = choose_d3d11_color_scratch_format(c_desc.Format);
            const DXGI_FORMAT output_scratch_fmt = choose_d3d11_color_scratch_format(o_desc.Format);
            bool center_created = false;
            if (!ensure_subfeature(
                    s, dev.Get(), context, *ngx, lane.center,
                    plan.layout.center_render_w, plan.layout.center_render_h,
                    plan.layout.center_out_w, plan.layout.center_out_h,
                    create_flags, perf_quality, center_ngx_preset,
                    true, mv_low_res, color_scratch_fmt, output_scratch_fmt, mv_scratch_fmt, use_bias, meta, &center_created)) {
                set_fallback_status(s, meta.is_ray_reconstruction
                    ? "Fallback: D3D11 center DLSS RR sub-feature creation failed"
                    : "Fallback: D3D11 center DLSS sub-feature creation failed");
                return false;
            }
            if (center_created) lane.debounce.has_prev_layout = false;
            if (center_created || lane.center.needs_reset) any_created_or_reset = true;

            if (run_periph_dlss) {
                bool periph_created = false;
                if (!ensure_subfeature(
                        s, dev.Get(), context, *ngx, lane.periph,
                        plan.layout.periph_render_w, plan.layout.periph_render_h,
                        plan.layout.periph_out_w, plan.layout.periph_out_h,
                        create_flags, perf_quality, periph_ngx_preset,
                        periph_needs_pack, mv_low_res, color_scratch_fmt, output_scratch_fmt, mv_scratch_fmt, use_bias && periph_needs_pack, meta, &periph_created)) {
                    set_fallback_status(s, meta.is_ray_reconstruction
                        ? "Fallback: D3D11 periphery DLSS RR sub-feature creation failed"
                        : "Fallback: D3D11 periphery DLSS sub-feature creation failed");
                    return false;
                }
                if (periph_created || lane.periph.needs_reset) any_created_or_reset = true;
            } else if (lane.periph.handle || lane.periph.scratch_output.texture) {
                lane.periph.retire(s.retired, s.eval_counter);
            }

            preps[pass] = {eye_idx, &lane, plan, run_periph_dlss, periph_needs_pack};
        }

        // Phase B: bracket steady-state foveated GPU work (pack + DLSS + composite).
        const int fov_timing_tok = any_created_or_reset ? -1 : s.dev_ctx.begin_timing(context, false);
        int final_ngx_result = NVSDK_NGX_Result_Success;

        {
            D3D11ComputeStateGuard state_guard(context);
            ID3D11Resource* exposure_res = get_or<ID3D11Resource*>(caller_params, NVSDK_NGX_Parameter_ExposureTexture, nullptr);

            for (int pass = 0; pass < eye_count; ++pass) {
                const auto& prep = preps[pass];
                D3D11EyeLane& lane = *prep.lane;
                const EyeFoveatedLayout& layout = prep.plan.layout;

                const std::uint32_t eye_render_w = layout.eye_render_w;
                const std::uint32_t eye_render_h = layout.eye_render_h;
                const std::uint32_t eye_out_w = layout.eye_output_w;
                const std::uint32_t eye_out_h = layout.eye_output_h;

                const std::uint32_t rel_rx = layout.center_render_x - c_sub_x;
                const std::uint32_t rel_ry = layout.center_render_y - c_sub_y;
                const std::uint32_t eye_rel_x = layout.eye_render_x - c_sub_x;
                const std::uint32_t eye_rel_y = layout.eye_render_y - c_sub_y;
                const std::uint32_t eye_m_w = mv_low_res ? eye_render_w : eye_out_w;
                const std::uint32_t eye_m_h = mv_low_res ? eye_render_h : eye_out_h;
                const std::uint32_t eye_m_x = m_sub_x + (is_sbs ? static_cast<std::uint32_t>(pass) * eye_m_w : 0u);
                const std::uint32_t eye_m_y = m_sub_y;
                const std::uint32_t mv_crop_x = static_cast<std::uint32_t>(std::lround(layout.eval_u0 * layout.eye_output_w));
                const std::uint32_t mv_crop_y = static_cast<std::uint32_t>(std::lround(layout.eval_v0 * layout.eye_output_h));

                // 1) Pack center crop into zero-origin scratch inputs.
                PackConstants pc{};
                pc.dst_size[0] = layout.center_render_w;
                pc.dst_size[1] = layout.center_render_h;
                pc.src_color_origin[0] = layout.center_render_x;
                pc.src_color_origin[1] = layout.center_render_y;
                pc.src_depth_origin[0] = d_sub_x + rel_rx;
                pc.src_depth_origin[1] = d_sub_y + rel_ry;
                pc.src_mv_origin[0] = mv_low_res ? (m_sub_x + rel_rx) : (eye_m_x + mv_crop_x);
                pc.src_mv_origin[1] = mv_low_res ? (m_sub_y + rel_ry) : (eye_m_y + mv_crop_y);
                pc.src_bias_origin[0] = b_sub_x + rel_rx;
                pc.src_bias_origin[1] = b_sub_y + rel_ry;
                pc.src_color_extent[0] = layout.center_render_w;
                pc.src_color_extent[1] = layout.center_render_h;
                pc.src_depth_extent[0] = layout.center_render_w;
                pc.src_depth_extent[1] = layout.center_render_h;
                pc.src_mv_extent[0] = mv_low_res ? layout.center_render_w : layout.center_out_w;
                pc.src_mv_extent[1] = mv_low_res ? layout.center_render_h : layout.center_out_h;
                pc.src_bias_extent[0] = layout.center_render_w;
                pc.src_bias_extent[1] = layout.center_render_h;
                pc.src_color_max[0] = c_desc.Width > 0 ? c_desc.Width - 1u : 0u;
                pc.src_color_max[1] = c_desc.Height > 0 ? c_desc.Height - 1u : 0u;
                pc.src_depth_max[0] = d_desc.Width > 0 ? d_desc.Width - 1u : 0u;
                pc.src_depth_max[1] = d_desc.Height > 0 ? d_desc.Height - 1u : 0u;
                pc.src_mv_max[0] = m_desc.Width > 0 ? m_desc.Width - 1u : 0u;
                pc.src_mv_max[1] = m_desc.Height > 0 ? m_desc.Height - 1u : 0u;
                pc.src_bias_max[0] = (use_bias && b_desc.Width > 0) ? b_desc.Width - 1u : 0u;
                pc.src_bias_max[1] = (use_bias && b_desc.Height > 0) ? b_desc.Height - 1u : 0u;
                pc.mv_delta[0] = prep.plan.mv_delta_render_x;
                pc.mv_delta[1] = prep.plan.mv_delta_render_y;
                pc.flags = (use_bias ? 1u : 0u) | (mv_low_res ? 0u : 2u);

                if (!dispatch_pack_pass(
                        context, s.dev_ctx.pipelines, s.dev_ctx.pipelines.pack_center_cs.Get(), pc,
                        game_c_srv.Get(), game_d_srv.Get(), game_m_srv.Get(),
                        use_bias ? game_b_srv.Get() : nullptr,
                        lane.center.scratch_color.uav.Get(),
                        lane.center.scratch_depth.uav.Get(),
                        lane.center.scratch_mv.uav.Get(),
                        use_bias ? lane.center.scratch_bias.uav.Get() : nullptr)) {
                    s.dev_ctx.end_timing(context, fov_timing_tok);
                    set_fallback_status(s, "Fallback: D3D11 center pack dispatch failed");
                    return false;
                }

                if (!mv_low_res) {
                    PackConstants mv_pc = pc;
                    mv_pc.dst_size[0] = layout.center_out_w;
                    mv_pc.dst_size[1] = layout.center_out_h;
                    mv_pc.mv_delta[0] = prep.plan.mv_delta_full_x;
                    mv_pc.mv_delta[1] = prep.plan.mv_delta_full_y;
                    if (!dispatch_pack_pass(
                            context, s.dev_ctx.pipelines, s.dev_ctx.pipelines.pack_mv_full_cs.Get(), mv_pc,
                            game_c_srv.Get(), game_d_srv.Get(), game_m_srv.Get(), nullptr,
                            nullptr, nullptr, lane.center.scratch_mv.uav.Get(), nullptr)) {
                        s.dev_ctx.end_timing(context, fov_timing_tok);
                        set_fallback_status(s, "Fallback: D3D11 full-res MV pack dispatch failed");
                        return false;
                    }
                }

                // 1b) Optional Ray Reconstruction auxiliary G-buffer pack.
                auto pack_d3d11_rr_aux = [&](D3D11SubFeature& sub, std::uint32_t dst_w, std::uint32_t dst_h,
                                             std::uint32_t base_rel_x, std::uint32_t base_rel_y,
                                             std::uint32_t src_ext_w, std::uint32_t src_ext_h,
                                             bool downsample) -> bool {
                    std::vector<ComPtr<IUnknown>> retire_bag;
                    for (std::size_t i = 0; i < kRrAuxCount; ++i) {
                        const auto& desc = kRrAuxParams[i];
                        ID3D11Resource* src_aux = get_or<ID3D11Resource*>(caller_params, desc.resource_key, nullptr);
                        if (!src_aux) {
                            sub.params->Set(desc.resource_key, static_cast<ID3D11Resource*>(nullptr));
                            continue;
                        }
                        ComPtr<ID3D11Texture2D> aux_tex;
                        if (FAILED(src_aux->QueryInterface(IID_PPV_ARGS(aux_tex.GetAddressOf())))) return false;
                        D3D11_TEXTURE2D_DESC ad{};
                        aux_tex->GetDesc(&ad);
                        if (ad.ArraySize != 1 || ad.SampleDesc.Count != 1) return false;
                        const DXGI_FORMAT fmt = srv_uav_format_for_rr_aux(ad.Format);
                        if (fmt == DXGI_FORMAT_UNKNOWN) return false;
                        if (FAILED(sub.scratch_rr_aux[i].ensure(dev.Get(), dst_w, dst_h, fmt, retire_bag))) return false;
                        ComPtr<ID3D11ShaderResourceView> aux_srv;
                        if (!create_temp_srv(dev.Get(), aux_tex.Get(), fmt, aux_srv)) return false;

                        const std::uint32_t ax = desc.subrect_x_key ? get_or<std::uint32_t>(caller_params, desc.subrect_x_key, 0u) : c_sub_x;
                        const std::uint32_t ay = desc.subrect_y_key ? get_or<std::uint32_t>(caller_params, desc.subrect_y_key, 0u) : c_sub_y;
                        PackConstants apc{};
                        apc.dst_size[0] = dst_w;
                        apc.dst_size[1] = dst_h;
                        apc.src_color_origin[0] = ax + base_rel_x;
                        apc.src_color_origin[1] = ay + base_rel_y;
                        apc.src_color_extent[0] = src_ext_w;
                        apc.src_color_extent[1] = src_ext_h;
                        apc.src_color_max[0] = ad.Width > 0 ? ad.Width - 1u : 0u;
                        apc.src_color_max[1] = ad.Height > 0 ? ad.Height - 1u : 0u;
                        apc.flags = downsample ? 4u : 0u;

                        if (!dispatch_pack_pass(
                                context, s.dev_ctx.pipelines, s.dev_ctx.pipelines.pack_aux_cs.Get(), apc,
                                aux_srv.Get(), nullptr, nullptr, nullptr,
                                sub.scratch_rr_aux[i].uav.Get(), nullptr, nullptr, nullptr)) {
                            return false;
                        }
                        sub.params->Set(desc.resource_key, static_cast<ID3D11Resource*>(sub.scratch_rr_aux[i].texture.Get()));
                    }
                    if (!retire_bag.empty()) {
                        D3D11RetiredItem item{};
                        item.retire_after_eval = s.eval_counter + kRetireDelayEvals;
                        item.resources = std::move(retire_bag);
                        s.retired.push_back(std::move(item));
                    }
                    return true;
                };

                if (meta.is_ray_reconstruction) {
                    if (!pack_d3d11_rr_aux(lane.center, layout.center_render_w, layout.center_render_h,
                            rel_rx, rel_ry, layout.center_render_w, layout.center_render_h, false)) {
                        s.dev_ctx.end_timing(context, fov_timing_tok);
                        set_fallback_status(s, "Fallback: unsupported D3D11 RR G-buffer format");
                        return false;
                    }
                }

                // 2) Evaluate Center DLSS SR / RR.
                NVSDK_NGX_Parameter* cp = lane.center.params;
                cp->Set(NVSDK_NGX_Parameter_Color, static_cast<ID3D11Resource*>(lane.center.scratch_color.texture.Get()));
                cp->Set(NVSDK_NGX_Parameter_Depth, static_cast<ID3D11Resource*>(lane.center.scratch_depth.texture.Get()));
                cp->Set(NVSDK_NGX_Parameter_MotionVectors, static_cast<ID3D11Resource*>(lane.center.scratch_mv.texture.Get()));
                cp->Set(NVSDK_NGX_Parameter_Output, static_cast<ID3D11Resource*>(lane.center.scratch_output.texture.Get()));
                cp->Set(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask,
                    use_bias ? static_cast<ID3D11Resource*>(lane.center.scratch_bias.texture.Get()) : nullptr);
                cp->Set(NVSDK_NGX_Parameter_ExposureTexture, exposure_res);
                copy_eval_scalars_common(cp, caller_params, 1.0f, 1.0f, 1.0f, 1.0f, lane.center.needs_reset);
                set_zero_subrects(cp, layout.center_render_w, layout.center_render_h);
                if (meta.is_ray_reconstruction) {
                    set_zero_rr_subrects(cp);
                    copy_rr_matrices(cp, caller_params,
                        layout.eval_u0, layout.eval_v0, layout.eval_u1, layout.eval_v1,
                        true, lane.center.cropped_view_to_clip);
                }

                const int c_res = ngx->evaluate(context, lane.center.handle, cp, nullptr);
                if (NVSDK_NGX_FAILED(c_res)) {
                    s.dev_ctx.end_timing(context, fov_timing_tok);
                    s.diag.log(kD3D11DiagLogFile, "center_eval_failed", static_cast<std::uint32_t>(c_res),
                        meta.handle_id, static_cast<std::uint64_t>(prep.eye_idx));
                    set_fallback_status(s, meta.is_ray_reconstruction
                        ? "Fallback: D3D11 center DLSS RR evaluation failed"
                        : "Fallback: D3D11 center DLSS evaluation failed");
                    return false;
                }
                lane.center.needs_reset = false;
                lane.debounce.prev_layout = layout;
                lane.debounce.has_prev_layout = true;
                final_ngx_result = c_res;

                // 3) Evaluate Periphery DLSS SR / RR (if enabled).
                if (prep.run_periph_dlss) {
                    const float p_scale_x = layout.periph_mv_scale_x;
                    const float p_scale_y = layout.periph_mv_scale_y;
                    NVSDK_NGX_Parameter* pp = lane.periph.params;
                    pp->Set(NVSDK_NGX_Parameter_Output, static_cast<ID3D11Resource*>(lane.periph.scratch_output.texture.Get()));
                    pp->Set(NVSDK_NGX_Parameter_ExposureTexture, exposure_res);

                    if (prep.periph_needs_pack) {
                        PackConstants ppc{};
                        ppc.dst_size[0] = layout.periph_render_w;
                        ppc.dst_size[1] = layout.periph_render_h;
                        ppc.src_color_origin[0] = layout.eye_render_x;
                        ppc.src_color_origin[1] = layout.eye_render_y;
                        ppc.src_depth_origin[0] = d_sub_x + eye_rel_x;
                        ppc.src_depth_origin[1] = d_sub_y + eye_rel_y;
                        ppc.src_mv_origin[0] = eye_m_x;
                        ppc.src_mv_origin[1] = eye_m_y;
                        ppc.src_bias_origin[0] = b_sub_x + eye_rel_x;
                        ppc.src_bias_origin[1] = b_sub_y + eye_rel_y;
                        ppc.src_color_extent[0] = eye_render_w;
                        ppc.src_color_extent[1] = eye_render_h;
                        ppc.src_depth_extent[0] = eye_render_w;
                        ppc.src_depth_extent[1] = eye_render_h;
                        ppc.src_mv_extent[0] = eye_m_w;
                        ppc.src_mv_extent[1] = eye_m_h;
                        ppc.src_bias_extent[0] = eye_render_w;
                        ppc.src_bias_extent[1] = eye_render_h;
                        ppc.src_color_max[0] = c_desc.Width > 0 ? c_desc.Width - 1u : 0u;
                        ppc.src_color_max[1] = c_desc.Height > 0 ? c_desc.Height - 1u : 0u;
                        ppc.src_depth_max[0] = d_desc.Width > 0 ? d_desc.Width - 1u : 0u;
                        ppc.src_depth_max[1] = d_desc.Height > 0 ? d_desc.Height - 1u : 0u;
                        ppc.src_mv_max[0] = m_desc.Width > 0 ? m_desc.Width - 1u : 0u;
                        ppc.src_mv_max[1] = m_desc.Height > 0 ? m_desc.Height - 1u : 0u;
                        ppc.src_bias_max[0] = (use_bias && b_desc.Width > 0) ? b_desc.Width - 1u : 0u;
                        ppc.src_bias_max[1] = (use_bias && b_desc.Height > 0) ? b_desc.Height - 1u : 0u;
                        ppc.flags = (use_bias ? 1u : 0u) | (mv_low_res ? 0u : 2u);

                        if (!dispatch_pack_pass(
                                context, s.dev_ctx.pipelines, s.dev_ctx.pipelines.downsample_periph_cs.Get(), ppc,
                                game_c_srv.Get(), game_d_srv.Get(), game_m_srv.Get(),
                                use_bias ? game_b_srv.Get() : nullptr,
                                lane.periph.scratch_color.uav.Get(),
                                lane.periph.scratch_depth.uav.Get(),
                                lane.periph.scratch_mv.uav.Get(),
                                use_bias ? lane.periph.scratch_bias.uav.Get() : nullptr)) {
                            s.dev_ctx.end_timing(context, fov_timing_tok);
                            set_fallback_status(s, "Fallback: D3D11 periphery downsample failed");
                            return false;
                        }
                        if (!mv_low_res) {
                            PackConstants mv_ppc = ppc;
                            mv_ppc.dst_size[0] = layout.periph_out_w;
                            mv_ppc.dst_size[1] = layout.periph_out_h;
                            if (!dispatch_pack_pass(
                                    context, s.dev_ctx.pipelines, s.dev_ctx.pipelines.pack_mv_full_cs.Get(), mv_ppc,
                                    game_c_srv.Get(), game_d_srv.Get(), game_m_srv.Get(), nullptr,
                                    nullptr, nullptr, lane.periph.scratch_mv.uav.Get(), nullptr)) {
                                s.dev_ctx.end_timing(context, fov_timing_tok);
                                set_fallback_status(s, "Fallback: D3D11 periphery full-res MV pack failed");
                                return false;
                            }
                        }
                        if (meta.is_ray_reconstruction) {
                            if (!pack_d3d11_rr_aux(lane.periph, layout.periph_render_w, layout.periph_render_h,
                                    eye_rel_x, eye_rel_y, eye_render_w, eye_render_h, true)) {
                                s.dev_ctx.end_timing(context, fov_timing_tok);
                                set_fallback_status(s, "Fallback: unsupported D3D11 periphery RR G-buffer format");
                                return false;
                            }
                        }

                        pp->Set(NVSDK_NGX_Parameter_Color, static_cast<ID3D11Resource*>(lane.periph.scratch_color.texture.Get()));
                        pp->Set(NVSDK_NGX_Parameter_Depth, static_cast<ID3D11Resource*>(lane.periph.scratch_depth.texture.Get()));
                        pp->Set(NVSDK_NGX_Parameter_MotionVectors, static_cast<ID3D11Resource*>(lane.periph.scratch_mv.texture.Get()));
                        pp->Set(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask,
                            use_bias ? static_cast<ID3D11Resource*>(lane.periph.scratch_bias.texture.Get()) : nullptr);
                        copy_eval_scalars_common(pp, caller_params, p_scale_x, p_scale_y, p_scale_x, p_scale_y, lane.periph.needs_reset);
                        set_zero_subrects(pp, layout.periph_render_w, layout.periph_render_h);
                    } else {
                        if (meta.is_ray_reconstruction) {
                            for (const auto& desc : kRrAuxParams) {
                                pp->Set(desc.resource_key, get_or<ID3D11Resource*>(caller_params, desc.resource_key, nullptr));
                            }
                        }
                        pp->Set(NVSDK_NGX_Parameter_Color, color_res);
                        pp->Set(NVSDK_NGX_Parameter_Depth, depth_res);
                        pp->Set(NVSDK_NGX_Parameter_MotionVectors, mv_res);
                        pp->Set(NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask, use_bias ? bias_res : nullptr);
                        copy_eval_scalars_common(pp, caller_params, 1.0f, 1.0f, 1.0f, 1.0f, lane.periph.needs_reset);
                        set_zero_subrects(pp, eye_render_w, eye_render_h);
                    }
                    if (meta.is_ray_reconstruction) {
                        set_zero_rr_subrects(pp);
                        copy_rr_matrices(pp, caller_params,
                            is_sbs ? (prep.eye_idx == 1 ? 0.5f : 0.0f) : 0.0f, 0.0f,
                            is_sbs ? (prep.eye_idx == 1 ? 1.0f : 0.5f) : 1.0f, 1.0f,
                            is_sbs, lane.periph.cropped_view_to_clip);
                    }

                    const int p_res = ngx->evaluate(context, lane.periph.handle, pp, nullptr);
                    if (NVSDK_NGX_FAILED(p_res)) {
                        s.dev_ctx.end_timing(context, fov_timing_tok);
                        s.diag.log(kD3D11DiagLogFile, "periph_eval_failed", static_cast<std::uint32_t>(p_res),
                            meta.handle_id, static_cast<std::uint64_t>(prep.eye_idx));
                        set_fallback_status(s, "Fallback: D3D11 periphery DLSS evaluation failed");
                        return false;
                    }
                    lane.periph.needs_reset = false;
                }

                // 4) Composite center + periphery into game's Output texture.
                CompositeConstants cc{};
                cc.eye_out_origin[0] = layout.eye_output_x;
                cc.eye_out_origin[1] = layout.eye_output_y;
                cc.eye_out_size[0] = eye_out_w;
                cc.eye_out_size[1] = eye_out_h;

                ID3D11ShaderResourceView* periph_srv = nullptr;
                if (prep.run_periph_dlss) {
                    periph_srv = lane.periph.scratch_output.srv.Get();
                    cc.periph_uv_origin[0] = 0.0f;
                    cc.periph_uv_origin[1] = 0.0f;
                    cc.periph_uv_extent[0] = 1.0f;
                    cc.periph_uv_extent[1] = 1.0f;
                    cc.periph_uv_min[0] = 0.5f / static_cast<float>(layout.periph_out_w);
                    cc.periph_uv_min[1] = 0.5f / static_cast<float>(layout.periph_out_h);
                    cc.periph_uv_max[0] = 1.0f - cc.periph_uv_min[0];
                    cc.periph_uv_max[1] = 1.0f - cc.periph_uv_min[1];
                } else {
                    periph_srv = game_c_srv.Get();
                    const float cw = static_cast<float>(c_desc.Width);
                    const float ch = static_cast<float>(c_desc.Height);
                    cc.periph_uv_origin[0] = static_cast<float>(layout.eye_render_x) / cw;
                    cc.periph_uv_origin[1] = static_cast<float>(layout.eye_render_y) / ch;
                    cc.periph_uv_extent[0] = static_cast<float>(eye_render_w) / cw;
                    cc.periph_uv_extent[1] = static_cast<float>(eye_render_h) / ch;
                    cc.periph_uv_min[0] = (static_cast<float>(layout.eye_render_x) + 0.5f) / cw;
                    cc.periph_uv_min[1] = (static_cast<float>(layout.eye_render_y) + 0.5f) / ch;
                    cc.periph_uv_max[0] = (static_cast<float>(layout.eye_render_x + eye_render_w) - 0.5f) / cw;
                    cc.periph_uv_max[1] = (static_cast<float>(layout.eye_render_y + eye_render_h) - 0.5f) / ch;
                }

                const float eval_w = (std::max)(layout.eval_u1 - layout.eval_u0, 1e-5f);
                const float eval_h = (std::max)(layout.eval_v1 - layout.eval_v0, 1e-5f);
                cc.eval_uv_origin[0] = layout.eval_u0;
                cc.eval_uv_origin[1] = layout.eval_v0;
                cc.eval_uv_inv_size[0] = 1.0f / eval_w;
                cc.eval_uv_inv_size[1] = 1.0f / eval_h;
                cc.disp_bounds[0] = layout.disp_u0;
                cc.disp_bounds[1] = layout.disp_v0;
                cc.disp_bounds[2] = layout.disp_u1;
                cc.disp_bounds[3] = layout.disp_v1;
                cc.feather_uv[0] = layout.feather_u;
                cc.feather_uv[1] = layout.feather_v;
                cc.debug_box = s.config.debug_box ? 1u : 0u;
                cc.elliptical_mask = s.config.elliptical_mask ? 1u : 0u;

                if (!dispatch_composite_pass(
                        context, s.dev_ctx.pipelines, cc,
                        periph_srv, lane.center.scratch_output.srv.Get(), game_o_uav.Get())) {
                    s.dev_ctx.end_timing(context, fov_timing_tok);
                    set_fallback_status(s, "Fallback: D3D11 composite dispatch failed");
                    return false;
                }

                s.eye_width = eye_out_w;
                s.eye_height = eye_out_h;
                s.center_width_px = layout.center_out_w;
                s.center_height_px = layout.center_out_h;
                s.periph_width_px = prep.run_periph_dlss ? layout.periph_out_w : 0u;
                s.periph_height_px = prep.run_periph_dlss ? layout.periph_out_h : 0u;
            }
        }

        s.dev_ctx.end_timing(context, fov_timing_tok);
        if (s.diag.enabled && (s.eval_counter % 300u) == 0u) {
            const std::uint32_t flags =
                (s.timing.baseline_valid ? 1u : 0u) |
                (s.timing.foveated_valid ? 2u : 0u) |
                (s.dev_ctx.timing_ready() ? 4u : 0u);
            s.diag.log(kD3D11DiagLogFile, "timing", flags,
                static_cast<std::uint64_t>(s.timing.baseline_ms * 1000.0f),
                static_cast<std::uint64_t>(s.timing.foveated_ms * 1000.0f));
        }
        s.active = true;
        s.fallback = false;
        s.message = "Active (D3D11)";
        if (out_ngx_result) *out_ngx_result = final_ngx_result;
        return true;
    } catch (...) {
        return false;
    }
}

void d3d11_shutdown() noexcept {
    try {
        auto& s = engine();
        std::scoped_lock lock(s.mutex);
        for (auto& [k, lane] : s.lanes) {
            lane.center.retire(s.retired, s.eval_counter);
            lane.periph.retire(s.retired, s.eval_counter);
        }
        s.lanes.clear();
        s.source_features.clear();
        s.handle_eye_assignment.clear();
        collect_retired(s, true);
        s.dev_ctx.reset();
        s.timing.reset_all();
        s.active = false;
        s.fallback = false;
        s.diag.close();
    } catch (...) {
    }
}

} // namespace xrfg::foveated
