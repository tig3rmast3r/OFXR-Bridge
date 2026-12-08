#include "xrfg/native_ingress.hpp"
#include "xrfg/upscaler_observation.hpp"
#include "xrfg/d3d11_dlss_guides.hpp"
#include "xrfg/dlss_input_region.hpp"
#include "xrfg/d3d11_guide_transport.hpp"
#include "xrfg/d3d12_native_binding.hpp"
#include "xrfg/neural_rendering.hpp"
#include "xrfg/luke_color_origin.hpp"
#include "xrfg/embedded_control.hpp"
#include "xrfg/luke_render_identity.hpp"
#include "xrfg/eye_frame_metadata.h"
#include "xrfg/native_ingress/DaysGoneCameraSource.h"
#include "xrfg/foveated_bridge.hpp"
#include "xrfg/foveated_math.hpp"
#include <nvsdk_ngx.h>
#include <safetyhook.hpp>
#include <windows.h>
#include <wrl/client.h>
#include <array>
#include <mutex>
#include <unordered_map>
#include <cstring>

namespace xrfg::native_ingress {
namespace {
using Microsoft::WRL::ComPtr;
template<class T>T get(const NVSDK_NGX_Parameter* p,const char* key,T fallback={}) {
    T value=fallback;return p&&NVSDK_NGX_SUCCEED(p->Get(key,&value))?value:fallback;
}
template<class T>ComPtr<T> native(T* input) {
    ComPtr<T> output;IUnknown* borrowed{};
    if(d3d_native::get_borrowed(input,&borrowed))borrowed->QueryInterface(IID_PPV_ARGS(&output));
    return output;
}
// BindFlags<<32 | DXGI format, for the capture log.
std::uint64_t describe(ID3D11Resource* resource) {
    ComPtr<ID3D11Texture2D> texture;D3D11_TEXTURE2D_DESC desc{};
    if(!resource||FAILED(resource->QueryInterface(IID_PPV_ARGS(texture.GetAddressOf()))))return 0;
    texture->GetDesc(&desc);return (std::uint64_t{desc.BindFlags}<<32)|desc.Format;
}
std::uint64_t pack(std::uint32_t high,std::uint32_t low){return (std::uint64_t{high}<<32)|low;}
// Width<<32 | height.
std::uint64_t extent(ID3D11Resource* resource) {
    ComPtr<ID3D11Texture2D> texture;D3D11_TEXTURE2D_DESC desc{};
    if(!resource||FAILED(resource->QueryInterface(IID_PPV_ARGS(texture.GetAddressOf()))))return 0;
    texture->GetDesc(&desc);return pack(desc.Width,desc.Height);
}
std::uint32_t bits(float value){std::uint32_t result{};std::memcpy(&result,&value,sizeof(result));return result;}
bool skyrim_vr_process() {
    static const bool selected=[] {
        wchar_t process[MAX_PATH]{};GetModuleFileNameW(nullptr,process,MAX_PATH);
        const auto* basename=wcsrchr(process,L'\\');basename=basename?basename+1:process;
        return !_wcsicmp(basename,L"SkyrimVR.exe");
    }();
    return selected;
}
// Scalar queries preserve the exact immutable native evaluation table. Only
// transport-owned GPU objects are substituted; callers' maps are never edited.
// Depth is withheld when this evaluation's depth did not cross over.
struct Parameters final:NVSDK_NGX_Parameter {
    const NVSDK_NGX_Parameter* base{};D3D11GuideTransport* transport{};bool depth{true};
    Parameters(const NVSDK_NGX_Parameter* p,D3D11GuideTransport* t,bool has_depth):base(p),transport(t),depth(has_depth){}
#define SCALAR(T) void Set(const char*,T)override{} NVSDK_NGX_Result Get(const char* n,T* v)const override{return base->Get(n,v);}
    SCALAR(unsigned long long) SCALAR(float) SCALAR(double) SCALAR(unsigned int) SCALAR(int)
#undef SCALAR
    void Set(const char*,ID3D11Resource*)override{}void Set(const char*,ID3D12Resource*)override{}void Set(const char*,void*)override{}
    NVSDK_NGX_Result Get(const char* n,ID3D11Resource** v)const override{return base->Get(n,v);}
    static bool substituted(const char* n) {
        return !strcmp(n,NVSDK_NGX_Parameter_Color)||!strcmp(n,NVSDK_NGX_Parameter_Output)||
            !strcmp(n,NVSDK_NGX_Parameter_MotionVectors)||!strcmp(n,NVSDK_NGX_Parameter_Depth);
    }
    ID3D12Resource* resource(const char* n)const {
        if(!strcmp(n,NVSDK_NGX_Parameter_Color))return transport->resource(D3D11GuideTransport::color);
        if(!strcmp(n,NVSDK_NGX_Parameter_Output))return transport->resource(D3D11GuideTransport::output);
        if(!strcmp(n,NVSDK_NGX_Parameter_MotionVectors))return transport->resource(D3D11GuideTransport::motion);
        if(!strcmp(n,NVSDK_NGX_Parameter_Depth))return depth?transport->resource(D3D11GuideTransport::depth):nullptr;
        return nullptr;
    }
    NVSDK_NGX_Result Get(const char* n,ID3D12Resource** v)const override {
        if(auto* r=resource(n)){*v=r;return NVSDK_NGX_Result_Success;}return NVSDK_NGX_Result_FAIL_InvalidParameter;
    }
    NVSDK_NGX_Result Get(const char* n,void** v)const override {
        if(auto* r=resource(n)){*v=r;return NVSDK_NGX_Result_Success;}
        // The game's own texture under these names is D3D11, never the D3D12
        // resource a reader expects: until the transport holds one (Output
        // before its first copy, withheld depth), there is none. NR read the
        // D3D11 output as D3D12 and crashed Ready or Not entering VR.
        if(substituted(n))return NVSDK_NGX_Result_FAIL_InvalidParameter;
        return base->Get(n,v);
    }
    void Reset()override{}
};
struct Feature {
    std::uint32_t identity{};NVSDK_NGX_Feature type{};int flags{};UINT width{},height{},out_width{},out_height{};bool flags_known{true};
    std::uint64_t owner{};
    // Last outcome and stream shape written to the capture log: one line per change.
    std::uint64_t noted{};std::array<std::uint64_t,5> described{};
    bool unwrapped_device_logged{};
    std::uint64_t daysgone_camera_sequence{};
    bool daysgone_context_admitted{};
    unsigned daysgone_source_status{~0U};
    std::uint64_t daysgone_source_next_report{};
    std::uint64_t daysgone_handoff_next_report{},daysgone_handoff_last{~0ULL};
    std::uint64_t daysgone_origin_next_report{},daysgone_origin_last{~0ULL};
    // Declared before transport so GPU resources retire before registration.
    std::shared_ptr<D3D11GuideCaptureOwner> capture_owner;
    std::unique_ptr<D3D11GuideTransport> transport;
    std::mutex mutex;
};
using Create=NVSDK_NGX_Result(*)(ID3D11DeviceContext*,NVSDK_NGX_Feature,NVSDK_NGX_Parameter*,NVSDK_NGX_Handle**);
using Evaluate=NVSDK_NGX_Result(*)(ID3D11DeviceContext*,const NVSDK_NGX_Handle*,const NVSDK_NGX_Parameter*,void*);
using Release=NVSDK_NGX_Result(*)(NVSDK_NGX_Handle*);
struct Module {SafetyHookInline create,evaluate,release;Create make{};Evaluate eval{};Release retire{};HMODULE retained{};bool typed_implementation{};};
struct Registry {
    std::mutex mutex;std::array<Module,3> modules;
    std::unordered_map<const NVSDK_NGX_Handle*,std::shared_ptr<Feature>> features;
    SafetyHookInline copy,region;
    using Copy=void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*,ID3D11Resource*,ID3D11Resource*);
    using Region=void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*,ID3D11Resource*,UINT,UINT,UINT,UINT,ID3D11Resource*,UINT,const D3D11_BOX*);
    Copy original_copy{};Region original_region{};
};
Registry& registry(){static auto* r=new Registry;return *r;}
thread_local unsigned depth{},outer_module{};
thread_local bool nested_evaluation{};
thread_local bool g_foveated_d3d11_internal_ngx{};

struct FoveatedD3D11InternalScope {
    bool prev{};
    FoveatedD3D11InternalScope() noexcept : prev(g_foveated_d3d11_internal_ngx) { g_foveated_d3d11_internal_ngx = true; }
    ~FoveatedD3D11InternalScope() { g_foveated_d3d11_internal_ngx = prev; }
};
void barrier(D3D11GuideTransport& t,D3D11GuideTransport::Role role,D3D12_RESOURCE_STATES from,D3D12_RESOURCE_STATES to) {
    if(!t.resource(role)||from==to)return;
    D3D12_RESOURCE_BARRIER b{};b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource=t.resource(role);b.Transition.StateBefore=from;b.Transition.StateAfter=to;
    b.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;t.list()->ResourceBarrier(1,&b);
}
void nr_guides(D3D11GuideTransport& t,bool enter) {
    for(auto role:{D3D11GuideTransport::color,D3D11GuideTransport::motion,D3D11GuideTransport::depth})
        barrier(t,role,enter?D3D12_RESOURCE_STATE_COMMON:D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            enter?D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE:D3D12_RESOURCE_STATE_COMMON);
}
void STDMETHODCALLTYPE copy(ID3D11DeviceContext* ctx,ID3D11Resource* dst,ID3D11Resource* src) {
    registry().original_copy(ctx,dst,src);propagate_d3d11_guide_receipt(dst,src);
}
void STDMETHODCALLTYPE region(ID3D11DeviceContext* ctx,ID3D11Resource* dst,UINT sub,UINT x,UINT y,UINT z,
    ID3D11Resource* src,UINT source_sub,const D3D11_BOX* box) {
    registry().original_region(ctx,dst,sub,x,y,z,src,source_sub,box);
    if(!sub&&!source_sub&&!x&&!y&&!z&&!box)propagate_d3d11_guide_receipt(dst,src);
}
void observe_copies(ID3D11DeviceContext* ctx) {
    auto& r=registry();std::scoped_lock lock(r.mutex);auto** table=*reinterpret_cast<void***>(ctx);
    if(!r.copy){r.copy=safetyhook::create_inline(table[47],reinterpret_cast<void*>(&copy),SafetyHookInline::StartDisabled);
        if(r.copy){r.original_copy=r.copy.original<Registry::Copy>();(void)r.copy.enable();}}
    if(!r.region){r.region=safetyhook::create_inline(table[46],reinterpret_cast<void*>(&region),SafetyHookInline::StartDisabled);
        if(r.region){r.original_region=r.region.original<Registry::Region>();(void)r.region.enable();}}
}
template<unsigned Slot>NVSDK_NGX_Result create(ID3D11DeviceContext* context,NVSDK_NGX_Feature type,
    NVSDK_NGX_Parameter* p,NVSDK_NGX_Handle** output) {
    if(g_foveated_d3d11_internal_ngx)return registry().modules[Slot].make(context,type,p,output);
    const auto result=registry().modules[Slot].make(context,type,p,output);
    if(NVSDK_NGX_SUCCEED(result)&&p&&output&&*output) {
        auto f=std::make_shared<Feature>();f->type=type;f->identity=allocate_handle_key();
        f->flags=get<int>(p,NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags);
        f->flags_known=NVSDK_NGX_SUCCEED(p->Get(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags,&f->flags));
        f->width=get<UINT>(p,NVSDK_NGX_Parameter_Width);f->height=get<UINT>(p,NVSDK_NGX_Parameter_Height);
        f->out_width=get<UINT>(p,NVSDK_NGX_Parameter_OutWidth);f->out_height=get<UINT>(p,NVSDK_NGX_Parameter_OutHeight);
        capture_log("d3d11_feature_create",pack(Slot,static_cast<std::uint32_t>(type)),static_cast<std::uint32_t>(f->flags),
            pack(f->width,f->height),pack(f->out_width,f->out_height));
        std::scoped_lock lock(registry().mutex);registry().features[*output]=f;
        if(type==NVSDK_NGX_Feature_SuperSampling || type==NVSDK_NGX_Feature_RayReconstruction) {
            if(const auto fapi=foveated::resolve_api(); fapi && fapi->on_d3d11_create) {
                foveated::SourceFeatureInfo finfo{};
                finfo.handle_id=f->identity;
                finfo.create_flags=f->flags;
                finfo.flags_known=f->flags_known;
                finfo.width=f->width;
                finfo.height=f->height;
                finfo.out_width=f->out_width;
                finfo.out_height=f->out_height;
                finfo.is_ray_reconstruction=(type==NVSDK_NGX_Feature_RayReconstruction);
                if(finfo.is_ray_reconstruction) {
                    int dm=1; UINT rm=0, hwd=1;
                    const bool dm_ok=NVSDK_NGX_SUCCEED(p->Get("DLSS.Denoise.Mode",&dm));
                    const bool rm_ok=NVSDK_NGX_SUCCEED(p->Get("DLSS.Roughness.Mode",&rm));
                    const bool hw_ok=NVSDK_NGX_SUCCEED(p->Get("DLSS.Use.HW.Depth",&hwd));
                    finfo.rr_denoise_mode=dm;
                    finfo.rr_roughness_mode=rm;
                    finfo.rr_use_hw_depth=hwd;
                    finfo.rr_params_known=dm_ok||rm_ok||hw_ok;
                }
                int pq{};
                if(NVSDK_NGX_SUCCEED(p->Get(NVSDK_NGX_Parameter_PerfQualityValue,&pq))) {
                    finfo.perf_quality=pq;finfo.perf_quality_known=true;
                }
                fapi->on_d3d11_create(&finfo);
            }
        }
    }return result;
}
template<unsigned Slot>NVSDK_NGX_Result evaluate(ID3D11DeviceContext* context,const NVSDK_NGX_Handle* handle,
    const NVSDK_NGX_Parameter* p,void* callback) {
    auto raw_original=[&]{return registry().modules[Slot].eval(context,handle,p,callback);};
    if(g_foveated_d3d11_internal_ngx||!p||!context||!handle)return raw_original();
    std::shared_ptr<Feature> f;{std::scoped_lock lock(registry().mutex);
        if constexpr(Slot<2)if(registry().modules[Slot].typed_implementation&&!registry().features.contains(handle)) {
            auto recovered=std::make_shared<Feature>();recovered->type=Slot==0?NVSDK_NGX_Feature_SuperSampling:NVSDK_NGX_Feature_RayReconstruction;
            const auto flags=NVSDK_NGX_SUCCEED(p->Get(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags,&recovered->flags));
            recovered->width=get<UINT>(p,NVSDK_NGX_Parameter_Width);recovered->height=get<UINT>(p,NVSDK_NGX_Parameter_Height);
            recovered->out_width=get<UINT>(p,NVSDK_NGX_Parameter_OutWidth);recovered->out_height=get<UINT>(p,NVSDK_NGX_Parameter_OutHeight);
            if(flags&&recovered->width&&recovered->height&&recovered->out_width&&recovered->out_height) {
                recovered->identity=allocate_handle_key();registry().features.emplace(handle,recovered);
                capture_log("d3d11_feature_recovered",pack(Slot,static_cast<std::uint32_t>(recovered->type)),static_cast<std::uint32_t>(recovered->flags),
                    pack(recovered->width,recovered->height),pack(recovered->out_width,recovered->out_height));
            }
        }
        auto it=registry().features.find(handle);
        if(it!=registry().features.end())f=it->second;}
    if(!f||(f->type!=NVSDK_NGX_Feature_SuperSampling&&f->type!=NVSDK_NGX_Feature_RayReconstruction))return raw_original();
    struct Scope{Scope(){++depth;}~Scope(){--depth;}} scope;
    if(depth!=1){if(Slot==outer_module)nested_evaluation=true;return raw_original();}outer_module=Slot;nested_evaluation=false;
    auto raw=[&]() -> NVSDK_NGX_Result {
        if(f->type!=NVSDK_NGX_Feature_SuperSampling && f->type!=NVSDK_NGX_Feature_RayReconstruction)return raw_original();
        const std::uint64_t stream_key=reinterpret_cast<std::uintptr_t>(handle);
        foveated::note_dlss_stream_eval(stream_key);
        const bool fov_on=foveated::is_enabled();
        if(!fov_on)return raw_original();
        const auto fapi=foveated::resolve_api();
        if(!fapi)return raw_original();

        auto unwrapped_ctx=native(context);
        ID3D11DeviceContext* eval_ctx=unwrapped_ctx ? unwrapped_ctx.Get() : context;
        foveated::SourceFeatureInfo finfo{};
        finfo.handle_id=f->identity;
        finfo.create_flags=f->flags;
        finfo.flags_known=f->flags_known;
        finfo.width=f->width;
        finfo.height=f->height;
        finfo.out_width=f->out_width;
        finfo.out_height=f->out_height;
        finfo.is_ray_reconstruction=(f->type==NVSDK_NGX_Feature_RayReconstruction);
        finfo.luke_detected=luke_detected();
        finfo.eye_hint=foveated::lookup_stream_eye(stream_key);
        if(finfo.luke_detected) {
            const auto cam=streamline_camera::current(false);
            if(cam.valid) {
                const auto proj=foveated::projection_info_from_matrix(cam.projection);
                finfo.dlss_optical_valid=proj.optical_valid;
                finfo.dlss_optical_u=proj.optical_u;
                finfo.dlss_optical_v=proj.optical_v;
                finfo.dlss_focal_valid=proj.focal_valid;
                finfo.dlss_focal_x=proj.focal_x;
                finfo.dlss_focal_y=proj.focal_y;
            }
        }
        if(fov_on && fapi->evaluate_d3d11) {
            foveated::D3D11NgxDispatch dispatch{};
            dispatch.create=reinterpret_cast<foveated::D3D11NgxDispatch::CreateFn>(registry().modules[Slot].make);
            dispatch.evaluate=reinterpret_cast<foveated::D3D11NgxDispatch::EvaluateFn>(registry().modules[Slot].eval);
            dispatch.release=reinterpret_cast<foveated::D3D11NgxDispatch::ReleaseFn>(registry().modules[Slot].retire);
            int fov_res=NVSDK_NGX_Result_Fail;
            FoveatedD3D11InternalScope internal_scope;
            if(fapi->evaluate_d3d11(eval_ctx,&finfo,p,&dispatch,&fov_res)) {
                return static_cast<NVSDK_NGX_Result>(fov_res);
            }
        }
        int timing_tok=-1;
        if(fapi->begin_baseline_timing_d3d11) {
            timing_tok=fapi->begin_baseline_timing_d3d11(eval_ctx,&finfo,p);
        }
        const auto res=raw_original();
        if(timing_tok>=0 && fapi->end_baseline_timing_d3d11) {
            fapi->end_baseline_timing_d3d11(eval_ctx,timing_tok);
        }
        return res;
    };
    observe_upscaler_inputs(get<ID3D11Resource*>(p,NVSDK_NGX_Parameter_MotionVectors) != nullptr,
        get<ID3D11Resource*>(p,NVSDK_NGX_Parameter_Depth) != nullptr);
    // When Frame Generation, AFW/OSR (Luke), and Neural Rendering are all off,
    // skip D3D11->D3D12 interop copies and jump straight to raw(), which still
    // evaluates Foveated DLSS directly on D3D11 with zero interop overhead.
    if (!embedded::snapshot().desired.enabled &&
        (!luke_detected() || embedded::afw_snapshot().desired.mode==0) &&
        !neural_rendering::status().enabled) return raw();
    if(luke_detected()&&!f->flags_known)return raw();
    auto ctx=native(context);if(!f||!ctx||ctx->GetType()!=D3D11_DEVICE_CONTEXT_IMMEDIATE)return raw();
    std::scoped_lock lock(f->mutex);
    // The evaluation's outcome, logged when it changes: code, HRESULT, detail.
    const auto note=[&](std::uint32_t code,HRESULT hr,std::uint64_t detail=0) {
        const auto key=pack(code,static_cast<std::uint32_t>(hr));if(f->noted==key)return;f->noted=key;
        capture_log("d3d11_evaluate",code,static_cast<std::uint32_t>(hr),detail,reinterpret_cast<std::uintptr_t>(handle));
    };
    ComPtr<ID3D11Device> game_device;ctx->GetDevice(&game_device);
    auto output=native(get<ID3D11Resource*>(p,NVSDK_NGX_Parameter_Output));
    auto motion=native(get<ID3D11Resource*>(p,NVSDK_NGX_Parameter_MotionVectors));
    // Wrappers such as ReShade 5.x proxy ID3D11Device/ID3D11DeviceContext but
    // not ID3D11Texture2D. When a resource reports the underlying native device
    // proven by a COM private-data round trip, switch to that native immediate
    // context so guide ownership, shared fences, and copies stay on one owner.
    if (auto* probe = motion ? motion.Get() : output.Get()) {
        ComPtr<ID3D11Device> resource_device;
        probe->GetDevice(&resource_device);
        ComPtr<IUnknown> ctx_id, res_id;
        if (game_device) game_device.As(&ctx_id);
        if (resource_device) resource_device.As(&res_id);
        if (ctx_id && res_id && ctx_id.Get() != res_id.Get() &&
            same_d3d11_device(game_device.Get(), resource_device.Get())) {
            ComPtr<ID3D11DeviceContext> native_ctx;
            resource_device->GetImmediateContext(&native_ctx);
            if (native_ctx && native_ctx->GetType() == D3D11_DEVICE_CONTEXT_IMMEDIATE) {
                if (!f->unwrapped_device_logged) {
                    f->unwrapped_device_logged = true;
                    capture_log("d3d11_device_unwrap",
                        reinterpret_cast<std::uintptr_t>(game_device.Get()),
                        reinterpret_cast<std::uintptr_t>(resource_device.Get()),
                        reinterpret_cast<std::uintptr_t>(ctx.Get()),
                        reinterpret_cast<std::uintptr_t>(native_ctx.Get()));
                }
                game_device = std::move(resource_device);
                ctx = std::move(native_ctx);
            }
        }
    }
    ComPtr<ID3D12Device> device;ComPtr<ID3D12CommandQueue> queue;std::uint64_t generation{};
    std::shared_ptr<D3D11GuideCaptureOwner> capture_owner;
    auto owner_result=acquire_d3d11_guide_owner(game_device.Get(),&device,&queue,&generation,&capture_owner);
    if(owner_result==HRESULT_FROM_WIN32(ERROR_NOT_READY)&&luke_detected()) {
        // Days Gone's game device is not Luke's XR submission device. Allocate
        // capture on the observed native game device; never borrow an arbitrary
        // same-adapter session's bridge or relax the exact-owner lookup.
        owner_result=create_d3d11_guide_capture_owner(game_device.Get(),capture_owner);
        if(SUCCEEDED(owner_result)) {
            owner_result=acquire_d3d11_guide_owner(game_device.Get(),&device,&queue,&generation);
            capture_log("d3d11_capture_owner",static_cast<std::uint32_t>(owner_result),
                reinterpret_cast<std::uintptr_t>(game_device.Get()),reinterpret_cast<std::uintptr_t>(device.Get()),
                reinterpret_cast<std::uintptr_t>(queue.Get()));
        }
    }
    if(FAILED(owner_result)) {
        const auto prev = f->noted;
        note(1,owner_result,reinterpret_cast<std::uintptr_t>(game_device.Get()));
        if (f->noted != prev) {
            std::uintptr_t first_owner{}; std::uint32_t owner_flags{};
            const auto owner_count = describe_d3d11_guide_owners(game_device.Get(), &first_owner, &owner_flags);
            capture_log("d3d11_owner_miss", owner_count, owner_flags, first_owner,
                reinterpret_cast<std::uintptr_t>(game_device.Get()));
        }
        return raw();
    }
    observe_copies(ctx.Get());configure_queue(queue.Get());
    if(f->owner!=generation){f->transport.reset();f->owner=generation;f->daysgone_context_admitted=false;}
    f->capture_owner=std::move(capture_owner);
    if(!f->transport){f->transport=std::make_unique<D3D11GuideTransport>();
        if(const auto hr=f->transport->initialize(ctx.Get(),device.Get(),queue.Get());FAILED(hr)){f->transport.reset();note(2,hr);return raw();}}
    auto& t=*f->transport;
    auto color=native(get<ID3D11Resource*>(p,NVSDK_NGX_Parameter_Color));
    auto depth_texture=native(get<ID3D11Resource*>(p,NVSDK_NGX_Parameter_Depth));
    // Depth is optional (0.2 V505): vectors alone drive Hybrid, as in Ready
    // or Not on 0.2. Luke Ross titles keep requiring it.
    if(!output||!motion||(!depth_texture&&luke_detected())) {
        note(3,S_OK,(output?1U:0U)|(motion?2U:0U)|(depth_texture?4U:0U));return raw();
    }
    const auto nr_state=neural_rendering::status();
    const bool need_pre_nr=color && nr_state.enabled && nr_state.before_sr;
    const bool need_post_nr=nr_state.enabled && !nr_state.before_sr;
    if(!need_pre_nr && t.resource(D3D11GuideTransport::color)!=nullptr) {
        t.release(D3D11GuideTransport::color);
    }
    if(const auto hr=t.begin();FAILED(hr)){note(4,hr);return raw();}
    const auto fail=[&]{(void)t.submit();return raw();};
    if(const auto hr=t.copy(D3D11GuideTransport::motion,motion.Get());FAILED(hr)){note(5,hr,describe(motion.Get()));return fail();}
    const HRESULT depth_result=depth_texture?t.copy(D3D11GuideTransport::depth,depth_texture.Get()):E_POINTER;
    if(FAILED(depth_result)&&luke_detected()){note(6,depth_result,describe(depth_texture.Get()));return fail();}
    if(need_pre_nr)if(const auto hr=t.copy(D3D11GuideTransport::color,color.Get());FAILED(hr)){note(7,hr,describe(color.Get()));return fail();}
    Parameters shadow(p,&t,SUCCEEDED(depth_result));
    DlssMotionVectorPublication g{};g.stream=reinterpret_cast<std::uintptr_t>(handle);
    g.producer_queue=queue.Get();g.verified_producer_device=device.Get();
    g.motion_vectors=t.resource(D3D11GuideTransport::motion);
    g.depth=SUCCEEDED(depth_result)?t.resource(D3D11GuideTransport::depth):nullptr;
    g.output_width=f->out_width;g.output_height=f->out_height;
    const bool low=(f->flags&NVSDK_NGX_DLSS_Feature_Flags_MVLowRes)!=0;
    const auto render_width=get<UINT>(p,NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width,f->width);
    const auto render_height=get<UINT>(p,NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height,f->height);
    g.motion_width=low?render_width:f->out_width;g.motion_height=low?render_height:f->out_height;
    g.depth_width=render_width;g.depth_height=render_height;
    g.output_x=get<UINT>(p,NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X);g.output_y=get<UINT>(p,NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y);
    g.motion_x=get<UINT>(p,NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X);g.motion_y=get<UINT>(p,NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y);
    g.depth_x=get<UINT>(p,NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X);g.depth_y=get<UINT>(p,NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y);
    g.scale_x=get<float>(p,NVSDK_NGX_Parameter_MV_Scale_X,1);g.scale_y=get<float>(p,NVSDK_NGX_Parameter_MV_Scale_Y,1);
    const std::array<std::uint32_t,4> reported_depth{g.depth_x,g.depth_y,g.depth_width,g.depth_height};
    const auto depth_extent=extent(depth_texture.Get());
    // Only SkyrimVR's upscaler fills the full eye slot behind a smaller
    // reported depth rect (V882). Fallout 4 VR (same PureDark upscaler family)
    // renders depth at the reported DRS subrect inside the 2*eye-wide texture.
    const bool depth_slot=g.depth&&!luke_detected()&&skyrim_vr_process()&&
        dlss_depth_fills_eye_slot(g.depth_x,g.depth_y,g.depth_width,g.depth_height,
        g.output_width,g.output_height,static_cast<std::uint32_t>(depth_extent>>32),
        static_cast<std::uint32_t>(depth_extent),g.scale_x);
    g.jitter_x=get<float>(p,NVSDK_NGX_Parameter_Jitter_Offset_X);g.jitter_y=get<float>(p,NVSDK_NGX_Parameter_Jitter_Offset_Y);
    g.reset=get<int>(p,NVSDK_NGX_Parameter_Reset)!=0;g.jittered=(f->flags&NVSDK_NGX_DLSS_Feature_Flags_MVJittered)!=0;
    g.depth_inverted=(f->flags&NVSDK_NGX_DLSS_Feature_Flags_DepthInverted)!=0;
    g.frame_time_delta_ms=get<float>(p,NVSDK_NGX_Parameter_FrameTimeDeltaInMsec,16.6667F);
    // As the Vulkan guides do: PureDark's Skyrim VR upscaler passes 0, which
    // the registry refuses with depth (1187 c=64), so Hybrid never got vectors.
    if(!(g.frame_time_delta_ms>0.0F)||g.frame_time_delta_ms>1000.0F)g.frame_time_delta_ms=16.6667F;
    bool daysgone_packet{},exact{};
    const bool daysgone=daysgone_camera_process();
    if(daysgone&&luke_detected()) {
        daysgone_camera_source::poll(true);
        const auto source=daysgone_camera_source::statistics();
        const auto source_now=GetTickCount64();
        if(f->daysgone_source_status!=source.status||source_now>=f->daysgone_source_next_report) {
            f->daysgone_source_status=source.status;
            f->daysgone_source_next_report=source_now+1000;
            capture_log("daysgone_native_source",source.status,source.queued,source.executed,source.taken);
        }
        daysgone_camera::Packet packet;
        const daysgone_camera::Binding binding{reinterpret_cast<std::uintptr_t>(context),reinterpret_cast<std::uintptr_t>(handle),
            reinterpret_cast<std::uintptr_t>(get<ID3D11Resource*>(p,NVSDK_NGX_Parameter_Color)),
            reinterpret_cast<std::uintptr_t>(get<ID3D11Resource*>(p,NVSDK_NGX_Parameter_Output)),
            reinterpret_cast<std::uintptr_t>(get<ID3D11Resource*>(p,NVSDK_NGX_Parameter_Depth)),
            reinterpret_cast<std::uintptr_t>(get<ID3D11Resource*>(p,NVSDK_NGX_Parameter_MotionVectors)),
            GetCurrentThreadId(),render_width,render_height,f->out_width,f->out_height,g.jitter_x,g.jitter_y,g.depth_inverted};
        streamline_camera::Camera camera;daysgone_camera::Rejection reason=daysgone_camera::Rejection::clock;
        exact=daysgone_camera_source::take(binding,f->daysgone_camera_sequence,packet,reason)&&
            daysgone_camera::decode(packet,binding,f->daysgone_camera_sequence,camera,reason);
        if(!exact) {
            record_native_camera_rejected();note(8,S_OK,static_cast<std::uint32_t>(reason));return fail();
        }
        const bool first_camera=!f->daysgone_camera_sequence;
        daysgone_packet=true;f->daysgone_camera_sequence=packet.sequence;
        daysgone_camera::apply(g,packet,camera,reinterpret_cast<std::uintptr_t>(game_device.Get()),
            embedded::afw_snapshot().desired.osr==2);
        record_native_camera_accepted();
        if(first_camera||packet.sequence%300==0)
            capture_log("d3d11_daysgone_camera",packet.frame,packet.sequence,pack(render_width,render_height),packet.flags);
    } else exact=apply_camera(g,nullptr);
    if(luke_detected()&&!exact){note(8,S_OK);return fail();}
    // The stream's shape (V520's lines), once per change of size or rectangle.
    if(const std::array<std::uint64_t,5> shape{pack(g.output_width,g.output_height),pack(g.motion_width,g.motion_height),
            pack(g.output_x,g.output_y),pack(g.motion_x,g.motion_y),pack(g.depth_x,g.depth_y)};f->described!=shape) {
        f->described=shape;
        capture_log("d3d11_stream",static_cast<std::uint32_t>(f->flags),shape[0],shape[1],pack(bits(g.scale_x),bits(g.scale_y)));
        capture_log("d3d11_stream_rects",shape[2],shape[3],shape[4],pack(g.depth_width,g.depth_height));
        capture_log("d3d11_stream_textures",extent(motion.Get()),extent(depth_texture.Get()),extent(output.Get()),
            describe(motion.Get()));
        if(depth_slot)capture_log("d3d11_stream_depth_slot",pack(reported_depth[0],reported_depth[1]),
            pack(reported_depth[2],reported_depth[3]),pack(g.depth_x,g.depth_y));
    }
    if(need_pre_nr) {
        nr_guides(t,true);
        const int nr_eye=foveated::lookup_stream_eye(reinterpret_cast<std::uintptr_t>(handle));
        neural_rendering::before_sr(f->identity,t.list(),&shadow,queue.Get(),nr_eye);
        nr_guides(t,false);
        if(const auto hr=t.submit();FAILED(hr)){if(daysgone_packet)note(12,hr);return raw();}
        if(const auto hr=t.copy_back(D3D11GuideTransport::color,color.Get());FAILED(hr)){
            if(daysgone_packet)note(13,hr);return raw();
        }
    }
    unsigned render_probe_before{},render_probe_after{};
    const auto selected_before=daysgone_packet?query_daysgone_camera_render(g.camera_position,&render_probe_before):std::optional<LukeRenderIdentity>{};
    const auto result=raw();
    if(NVSDK_NGX_FAILED(result)){
        if(!need_pre_nr)(void)t.submit();
        if(daysgone_packet)note(14,E_FAIL,static_cast<std::uint32_t>(result));
        return result;
    }
    if(daysgone_packet)if(const auto identity=stable_real_vr_render_identity(selected_before,
        query_daysgone_camera_render(g.camera_position,&render_probe_after)))
        g.eye_render={identity->object,identity->render,OFXR_EYE_SOURCE_REAL_VR,true};
    if(need_pre_nr)if(const auto hr=t.begin();FAILED(hr)){if(daysgone_packet)note(15,hr);return result;}
    if(const auto hr=t.copy(D3D11GuideTransport::output,output.Get());FAILED(hr)){
        if(daysgone_packet)note(16,hr);(void)t.submit();return result;
    }
    g.output=t.resource(D3D11GuideTransport::output);g.producer_command_list=t.list();
    g.resource_state=g.depth_resource_state=g.output_resource_state=D3D12_RESOURCE_STATE_COMMON;
    g.direct_output_receipt=!g.protect_snapshot_lifetime;
    const auto frame=publish_dlss_motion_vectors(g);
    // 9 refused; 10 published with depth (detail: depth's flags and format,
    // unpacked if packed); 11 published without (hr: why the depth failed).
    note(!frame?9:g.depth?10:11,depth_result,describe(depth_texture.Get()));
    if(need_post_nr) {
        nr_guides(t,true);
        barrier(t,D3D11GuideTransport::output,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        const int nr_eye=foveated::lookup_stream_eye(reinterpret_cast<std::uintptr_t>(handle));
        neural_rendering::after_sr(f->identity,t.list(),&shadow,queue.Get(),nr_eye);
        barrier(t,D3D11GuideTransport::output,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COMMON);
        nr_guides(t,false);
    }
    const auto reconstruction_mode=embedded::afw_snapshot().desired.mode;
    const bool mark_origin=!daysgone_packet&&frame&&g.protect_snapshot_lifetime&&reconstruction_mode!=0&&!nested_evaluation;
    LukeColorOriginRect origin_rectangle{};
    const auto origin_result=mark_origin
        ?mark_luke_color_origin(t.list(),g.output,frame->color_origin_token,D3D12_RESOURCE_STATE_COMMON,
            device.Get(),{g.output_x,g.output_y,g.output_width,g.output_height},DXGI_FORMAT_UNKNOWN,&origin_rectangle)
        :(daysgone_packet?S_FALSE:E_PENDING);
    if(daysgone_packet) {
        const unsigned flags=unsigned(g.protect_snapshot_lifetime)|(unsigned(reconstruction_mode!=0)<<1)|
            (unsigned(nested_evaluation)<<2)|(unsigned(mark_origin)<<3)|(unsigned(g.eye_render.producer!=0)<<4);
        const auto key=pack(flags,static_cast<std::uint32_t>(origin_result));
        const auto now=GetTickCount64();
        if(key!=f->daysgone_origin_last||now>=f->daysgone_origin_next_report) {
            f->daysgone_origin_last=key;f->daysgone_origin_next_report=now+1000;
            const auto token=frame?frame->color_origin_token:0;
            capture_log("d3d11_daysgone_origin",static_cast<std::uint32_t>(origin_result),token,
                pack(flags,static_cast<std::uint32_t>(reconstruction_mode)),pack(g.output_width,g.output_height));
            capture_log("d3d11_daysgone_eye_render",g.eye_render.owner,g.eye_render.render,
                g.source_clock_sequence,frame?frame->publication:0);
            capture_log("d3d11_daysgone_render_probe",render_probe_before,render_probe_after);
            capture_log("d3d11_daysgone_motion_contract",g.raw_motion_native_span,
                unsigned(g.raw_motion_native_span_confirmed)|(unsigned(g.compose_native_object_history)<<1)|
                    (unsigned(g.osr_native_cabin_motion)<<2)|(unsigned(g.raw_motion_color_aligned)<<3),
                pack(g.motion_x,g.motion_y),frame?frame->publication:0);
            if(mark_origin&&SUCCEEDED(origin_result))capture_log("d3d11_daysgone_origin_rect",token,
                pack(origin_rectangle.x,origin_rectangle.y),pack(origin_rectangle.width,origin_rectangle.height));
        }
    }
    const auto submitted=t.submit();
    const bool need_output_copyback=need_post_nr || (mark_origin && SUCCEEDED(origin_result));
    const auto copied_back=SUCCEEDED(submitted)
        ?(need_output_copyback ? t.copy_back(D3D11GuideTransport::output,output.Get()) : S_OK)
        :submitted;
    std::uint32_t handoff=FAILED(submitted)?1:FAILED(copied_back)?2:!frame?3:0;
    const auto handoff_result=FAILED(submitted)?submitted:copied_back;
    if(SUCCEEDED(submitted)&&SUCCEEDED(copied_back)&&frame) {
        set_d3d11_guide_receipt(output.Get(),{generation,g.stream,frame->publication,g.output_width,g.output_height});
        if(!claim_d3d11_guides(game_device.Get(),generation))handoff=4;
        if(daysgone_packet&&!f->daysgone_context_admitted) {
            std::uint32_t rejection{};
            if(admit_d3d11_luke_camera_context(game_device.Get(),generation,frame,&rejection)) {
                f->daysgone_context_admitted=true;
                capture_log("d3d11_daysgone_context",generation,frame->publication,
                    reinterpret_cast<std::uintptr_t>(device.Get()),reinterpret_cast<std::uintptr_t>(queue.Get()));
            }else handoff=1000+rejection;
        }
    }
    if(daysgone_packet) {
        const auto key=pack(handoff,static_cast<std::uint32_t>(handoff_result));
        const auto now=GetTickCount64();
        if(key!=f->daysgone_handoff_last||now>=f->daysgone_handoff_next_report) {
            f->daysgone_handoff_last=key;f->daysgone_handoff_next_report=now+1000;
            capture_log("d3d11_daysgone_handoff",handoff,static_cast<std::uint32_t>(handoff_result),generation,frame?frame->publication:0);
        }
    }
    return result;
}
template<unsigned Slot>NVSDK_NGX_Result release(NVSDK_NGX_Handle* handle) {
    if(g_foveated_d3d11_internal_ngx)return registry().modules[Slot].retire(handle);
    unsigned id{};{std::scoped_lock lock(registry().mutex);auto it=registry().features.find(handle);if(it!=registry().features.end())id=it->second->identity;}const auto stream=reinterpret_cast<std::uintptr_t>(handle);
    const auto result=registry().modules[Slot].retire(handle);
    if(NVSDK_NGX_SUCCEED(result)){std::shared_ptr<Feature> feature;
        {std::scoped_lock lock(registry().mutex);auto it=registry().features.find(handle);
        if(it!=registry().features.end()){feature=it->second;registry().features.erase(it);}}
        if(feature){std::scoped_lock lock(feature->mutex);retire_dlss_motion_vector_stream(stream);neural_rendering::retire_handle(id);}
        foveated::erase_stream_eye(stream);
        if(id)if(const auto fapi=foveated::resolve_api(); fapi && fapi->on_d3d11_release)fapi->on_d3d11_release(id);
    }
    return result;
}
template<unsigned Slot>void install(HMODULE module) {
    auto& m=registry().modules[Slot];if(!module||m.retained)return;
    auto c=GetProcAddress(module,"NVSDK_NGX_D3D11_CreateFeature"),e=GetProcAddress(module,"NVSDK_NGX_D3D11_EvaluateFeature"),
        r=GetProcAddress(module,"NVSDK_NGX_D3D11_ReleaseFeature");if(!c||!e||!r)return;
    HMODULE implementation{};GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,reinterpret_cast<LPCWSTR>(e),&implementation);
    m.typed_implementation=Slot<2&&implementation==module;
    m.create=safetyhook::create_inline(c,reinterpret_cast<void*>(&create<Slot>),SafetyHookInline::StartDisabled);
    m.evaluate=safetyhook::create_inline(e,reinterpret_cast<void*>(&evaluate<Slot>),SafetyHookInline::StartDisabled);
    m.release=safetyhook::create_inline(r,reinterpret_cast<void*>(&release<Slot>),SafetyHookInline::StartDisabled);
    if(!m.create||!m.evaluate||!m.release){m.create={};m.evaluate={};m.release={};return;}
    m.make=m.create.original<Create>();m.eval=m.evaluate.original<Evaluate>();m.retire=m.release.original<Release>();
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_PIN,reinterpret_cast<LPCWSTR>(e),&m.retained);
    (void)m.create.enable();(void)m.evaluate.enable();(void)m.release.enable();
}
}
bool daysgone_camera_process() noexcept {
    static const bool selected=[] {
        wchar_t path[32768]{};GetModuleFileNameW(nullptr,path,32768);
        const auto* base=wcsrchr(path,L'\\');return _wcsicmp(base?base+1:path,L"DaysGone.exe")==0;
    }();
    return selected;
}
void poll_d3d11_ngx() noexcept {try {
    daysgone_camera_source::poll(luke_detected());
    install<0>(GetModuleHandleW(L"nvngx_dlss.dll"));install<1>(GetModuleHandleW(L"nvngx_dlssd.dll"));
    install<2>(GetModuleHandleW(L"_nvngx.dll"));
}catch(...) {}}
}
