#include "xrfg/private_openxr_runtime.hpp"
#include "xrfg/private_output_distributor.hpp"
#include "xrfg/interface_metrics.hpp"
#include "xrfg/owned_d11_output.hpp"
#include "xrfg/private_d11_delivery.hpp"
#include "xrfg/private_pacing_buffer.hpp"
#include "xrfg/private_refresh_wait_policy.hpp"
#include "xrfg/rife_handoff_schedule.hpp"
#include "xrfg/independent_pacing.hpp"
#include "xrfg/hud_geometry_trace.hpp"
#include "xrfg/two_output_schedule.hpp"
#include "xrfg/two_frame_capture.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <limits>
#include <mutex>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <variant>
#include <vector>
#include <wrl/client.h>
#include <d3d11.h>

// An OpenXR handle's bits: a pointer on 64-bit platforms, a 64-bit integer on
// 32-bit ones (the 32-bit layer, 0.2 V576).
template <typename Handle>
[[nodiscard]] static std::uint64_t xr_handle_bits(Handle handle) noexcept {
    if constexpr (std::is_pointer_v<Handle>) return reinterpret_cast<std::uintptr_t>(handle);
    else return static_cast<std::uint64_t>(handle);
}

namespace xrfg {
namespace {
using Microsoft::WRL::ComPtr;
std::int64_t clock_ns() noexcept {
    LARGE_INTEGER q{},f{};QueryPerformanceCounter(&q);QueryPerformanceFrequency(&f);
    return q.QuadPart/f.QuadPart*1'000'000'000LL+
        q.QuadPart%f.QuadPart*1'000'000'000LL/f.QuadPart;
}
XrResult xr(HRESULT result) {return SUCCEEDED(result)?XR_SUCCESS:XR_ERROR_RUNTIME_FAILURE;}
template<class T> bool valid(const T* value,XrStructureType type) {
    return !value || (value->type==type && !value->next);
}
using Layer=std::variant<XrCompositionLayerProjection,XrCompositionLayerQuad,
    XrCompositionLayerCubeKHR,XrCompositionLayerCylinderKHR,
    XrCompositionLayerEquirectKHR,XrCompositionLayerEquirect2KHR>;
struct LayerCopy {
    Layer value;
    std::vector<XrCompositionLayerProjectionView> views;
    std::vector<XrCompositionLayerDepthInfoKHR> depths;
    std::optional<XrCompositionLayerColorScaleBiasKHR> color_scale;
    const XrCompositionLayerBaseHeader* header() {
        return std::visit([](auto& x){return reinterpret_cast<const XrCompositionLayerBaseHeader*>(&x);},value);
    }
};
} // namespace

struct PrivateOpenXrRuntime::Impl {
    using RetirementObserver=std::function<void(std::int64_t,std::int64_t,std::int64_t,std::int64_t)>;
    std::atomic<std::shared_ptr<RetirementObserver>> output_retired;
    std::atomic_bool next_batch_credit{};
    std::atomic<std::int64_t> next_batch_target{};
    std::atomic_uint source_credits{};
    std::atomic<std::shared_ptr<std::function<void(std::int64_t)>>> output_started;
    void notify_output_retired(std::int64_t returned,std::int64_t preparation=0,std::int64_t target=0,std::int64_t spare=0) {
        --source_credits;
        if(auto observer=output_retired.load())(*observer)(returned,preparation,target,spare);
    }
    struct PreparedTarget;
    struct Image {
        ComPtr<ID3D12Resource> d12;
        ComPtr<ID3D11Texture2D> d11;
        ComPtr<ID3D11Texture2D> delivery11;
        unsigned readers{};
        std::uint64_t generation{};
        std::uint64_t ui_publication{};
        std::uint64_t ready11_value{};
        std::uint64_t ready12_value{};
        ComPtr<ID3D12Fence> publication_fence;
        std::uint64_t publication_value{};
        std::shared_ptr<void> external_keepalive;
        bool acquired{},waited{};
    };
    struct Chain {
        XrSwapchain handle{};
        // Internally generated outputs may share this publication owner only
        // within one original source and identical resource/state contract.
        // Application handles retain their separate native XR ownership.
        std::shared_ptr<Chain> publication;
        XrSwapchain publication_source{};
        unsigned publication_lane{};
        unsigned publication_owners{};
        XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        std::vector<Image> images;
        ComPtr<ID3D12Device> d11_output_owner;
        std::vector<ComPtr<ID3D12Resource>> real12;
        std::vector<ComPtr<ID3D11Texture2D>> real11;
        std::deque<unsigned> acquired;
        std::optional<unsigned> released;
        std::optional<unsigned> completed_ui;
        std::uint64_t ui_publications{};
        bool optional_ui{};
        bool unshared_d11_depth{};
        bool local_only_depth{};
        bool external_backing{};
        unsigned cursor{};
        unsigned consumers{}; // retain the real XR chain until every native End finishes
        unsigned replay_users{};
        std::uint64_t release_serial{};
        bool destroying{};
        std::shared_ptr<PreparedTarget> latest_target,pending_target;
        std::vector<std::weak_ptr<PreparedTarget>> retained_targets;
        D3D12_RESOURCE_STATES image_state{D3D12_RESOURCE_STATE_RENDER_TARGET};
    };
    struct Lease {std::shared_ptr<Chain> chain;unsigned image{};std::uint64_t generation{};bool source_released{};
        ComPtr<ID3D12Fence> publication_fence;std::uint64_t publication_value{};
        ComPtr<ID3D12Resource> external_d12;std::shared_ptr<void> external_keepalive;};
    struct PreparedTarget {
        std::weak_ptr<Chain> chain;
        unsigned source{},index{},users{};
        std::uint64_t source_generation{};
        ComPtr<ID3D12Resource> external_d12;
        bool acquired{},waited{},ready_for_release{},released{};
    };
    struct Packet {
        bool batch_credit{};
        bool phase_head{};
        IndependentRecoveryTiming recovery;
        IndependentD3D11Copy d11_copy{};
        std::uint64_t accepted_ordinal{};
        std::int64_t first_output_target{},spare_ns{},copy_ns{};
        XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
        std::shared_ptr<InterfaceDeliveryReceipt> delivery;
        std::vector<LayerCopy> copies;
        std::vector<const XrCompositionLayerBaseHeader*> layers;
        std::vector<Lease> leases;
        std::vector<std::shared_ptr<PreparedTarget>> targets,copies_needed;
        std::uint64_t sequence{},ready{};
        std::int64_t accepted_at{},prepared_at{};
        std::atomic<std::int64_t> source_ready_at{};
        std::int64_t work_ns{},independent_available_at{},independent_due{};
        std::uint64_t batch_id{};
        std::atomic_bool expired_by_director{};
        std::atomic_bool deadline_observed{};
        std::atomic_bool source_ready{};
        bool director{true};
        bool adaptive_buffer{};
        bool clean_bypass{};
        bool rife_handoff{};
        bool aer_optical_handoff{};
        std::uint64_t policy_epoch{};
        bool pair_previous{}; // submit for the previous frame's slot time (pair_next_end_with_previous)
        XrTime content_time{}; // submit for this display time (set_next_end_content_time)
        std::uint64_t capture_token{};
        bool capture_recording{};
        unsigned copy_bank{2};
        std::uint64_t copy_value{};
        std::int64_t copy_started{},reserved_at{},binding_wait{};
        bool measure_copy{};
        bool copy_owns_sources{}; // the completion worker retires these readers, even after End
        bool used_producer_copy{};
        std::atomic<std::int64_t> copy_completed_at{};
    };
    struct WaitResult {
        XrFrameState prediction{XR_TYPE_FRAME_STATE};
        XrResult result{XR_SUCCESS};
        std::int64_t entered{},returned{};
        std::int64_t handoff{};
        std::uint64_t packet{},slot{};
    };
    struct WaitJob {std::int64_t target{};std::uint64_t accepted_ordinal{};};
    Options options;
    std::atomic<std::int64_t> independent_period{},independent_reserve{};
    std::atomic_bool director_enabled{true};
    std::atomic_bool clean_bypass{};
    std::atomic_bool passthrough_admission{};
    std::atomic_bool buffered{};
    std::atomic_bool ready_clock{};
    std::atomic_bool rife_handoff{};
    std::atomic_bool aer_optical_handoff{};
    std::atomic<std::int64_t> rife_gate_at{},rife_gate_period{};
    std::atomic_bool stable_phase{};
    std::uint64_t policy_epoch{}; // under accept_mutex
    std::mutex mutex,accept_mutex,copy_mutex,stop_mutex;
    std::condition_variable changed;
    bool independent_frame_requested{}; // mutex; reset for each session start
    bool destroying_session{}; // mutex; set when stop() is driven by xrDestroySession
    std::unordered_map<XrSwapchain,std::shared_ptr<Chain>> chains;
    std::vector<std::weak_ptr<Chain>> publication_pools;
    static Chain& destination(Chain& chain) noexcept {
        return chain.publication?*chain.publication:chain;
    }
    static D3D12_RESOURCE_STATES native_image_state(const Chain& chain) noexcept {
        return (chain.info.usageFlags&XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)
            ?D3D12_RESOURCE_STATE_DEPTH_WRITE:D3D12_RESOURCE_STATE_RENDER_TARGET;
    }
    static bool compatible(const Chain& chain,const XrSwapchainCreateInfo& info,
                           D3D12_RESOURCE_STATES state,XrSwapchain source,unsigned lane=0,
                           bool allow_app_sink=false) noexcept {
        const auto& a=chain.info;
        const bool state_ok=allow_app_sink || chain.image_state==state;
        const bool usage_ok=a.usageFlags==info.usageFlags ||
            (allow_app_sink &&
             (a.usageFlags&XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) &&
             !(a.usageFlags&XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) &&
             info.usageFlags==(a.usageFlags|XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT|XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT));
        const bool mip_ok=a.mipCount==info.mipCount ||
            (allow_app_sink && a.mipCount>1 && info.mipCount==1);
        return chain.publication_source==source && chain.publication_lane==lane && state_ok &&
            a.createFlags==info.createFlags && usage_ok && mip_ok &&
            a.format==info.format && a.sampleCount==info.sampleCount &&
            a.width==info.width && a.height==info.height && a.faceCount==info.faceCount &&
            a.arraySize==info.arraySize;
    }
    std::unique_ptr<PrivateOutputFifo<std::shared_ptr<Packet>>> fifo;
    std::thread consumer,preparer,waiter,copy_completer;
    std::deque<std::shared_ptr<Packet>> copying;
    bool preparer_done{true}; // mutex; completion drains even after stop
    bool copy_completion_active{}; // mutex; includes the current packet, outside copying
    std::size_t d11_deferred_publications{}; // mutex; older packets not yet in the prepared FIFO
    std::optional<WaitJob> wait_job;
    std::optional<WaitResult> wait_result;
    bool wait_active{};
    std::uint64_t accepted_packets{},content_wait_jobs{};
    std::unordered_map<std::uint64_t,bool> optical_wait_ordinals; // mutex; bounded by pending packets
    PrivateRefreshWaitPolicy refresh_wait_policy; // guarded by mutex
    bool stabilization_active{true}; // OFXR ON; independent of capacity, guarded by mutex
    std::size_t requested_capacity{}; // preserve Framework2/3 selection across Director switches
    std::deque<std::shared_ptr<Packet>> prepared;
    std::uint64_t binding_write{}; // mutex; current scoped packet on the D3D11 binding context
    std::weak_ptr<Packet> independent_preparing; // guarded by mutex
    std::atomic<std::uint64_t> independent_expired_count{};
    std::atomic<std::uint64_t> independent_delivered_count{},independent_idle_count{},independent_starved_count{},independent_severe_starved_count{};
    std::atomic<std::int64_t> independent_clean_subcap_until_ns{};
    std::atomic<std::int64_t> independent_passthrough_subcap_until_ns{};
    std::atomic<std::int64_t> independent_ready_residence{};
    IndependentPairHead independent_pair_head; // guarded by mutex
    std::atomic<std::int64_t> independent_cycle_at{};
    std::atomic<std::int64_t> independent_wait_slew_ns{};
    std::atomic_bool independent_runtime_half_rate{};
    std::atomic_uint optional_work_active{};
    std::atomic<std::int64_t> optional_work_finished{};
    std::atomic<std::int64_t> generation_initialized_at{};
    struct OptionalWork {
        Impl& owner;bool enabled;std::int64_t started{};
        OptionalWork(Impl& owner,bool enabled):owner(owner),enabled(enabled&&owner.options.independent_pacing) {
            if(this->enabled) {
                owner.optional_work_active.fetch_add(1);started=clock_ns();
                if(owner.tracing())owner.options.trace(99,0,started,0);
            }
        }
        ~OptionalWork() {
            if(!enabled)return;
            const auto finished=clock_ns();
            auto previous=owner.optional_work_finished.load();
            while(previous<finished && !owner.optional_work_finished.compare_exchange_weak(previous,finished)){}
            owner.optional_work_active.fetch_sub(1);
            if(owner.tracing())owner.options.trace(100,0,started,finished);
        }
    };
    std::atomic<std::int64_t> independent_interrupted_before{},independent_reserve_limit{};
    std::uint64_t last_independent_source_sequence{}; // mutex
    std::atomic<std::uint64_t> newest_independent_batch_id{};
    struct IndependentMiss {std::int64_t due{},available{};IndependentRecoveryTiming timing;bool fine_grained{};};
    std::deque<IndependentMiss> independent_misses; // queue-free availability; mutex guarded
    bool interrupted_slot(std::int64_t due,bool binding_handoff) const noexcept {
        return binding_handoff && due>0 && due<independent_interrupted_before.load();
    }
    // Deadline expiry sheds stale backlog so delivery jumps to a newer batch.
    // Never discard the newest accepted non-OSR batch when no newer batch
    // exists, which would otherwise starve delivery into stale `held` replays.
    bool superseded_independent_batch(const Packet& packet) const noexcept {
        return packet.content_time!=0 || packet.batch_id==0 ||
            newest_independent_batch_id.load(std::memory_order_acquire)>packet.batch_id;
    }
    std::int64_t independent_allowance(const Packet& packet,std::int64_t learned) const noexcept {
        // The already disrupted slots can use the full expiry allowance until
        // their finite deadlines pass. Expose only the learned reserve to
        // source admission so recovery cannot fund a new, deeper queue.
        return interrupted_slot(packet.independent_due,d11_binding_handoff(packet))
            ? independent_reserve_limit.load() : learned;
    }
    bool expired_independent(const Packet& packet) const noexcept {
        if(!superseded_independent_batch(packet))return false;
        const auto physical=independent_period.load();
        return independent_expired(packet.independent_due,clock_ns(),
            independent_allowance(packet,independent_reserve.load()),physical>0?physical:11'111'111);
    }
    std::atomic_bool stopping{true};
    unsigned refused_frames{};
    std::atomic_bool pair_next{};
    std::atomic<XrTime> next_content_time{};
    struct EndTiming {std::int64_t due{};bool phase_head{};DWORD thread{};IndependentRecoveryTiming recovery;IndependentD3D11Copy d11_copy{};std::uint64_t source_sequence{};};
    EndTiming next_independent_end; // passed to the submitting thread's reservation under mutex
    std::atomic<XrTime> last_end_display{}; // written by the consumer thread: the slot time of the last native End
    std::atomic<XrTime> last_end_prediction{}; // native cycle, independent of an OSR content timestamp
    std::atomic<XrTime> last_native_cycle_prediction{}; // latest native Wait prediction consumed (delivered or idle)
    XrResult failure{XR_SUCCESS};
    const char* failure_site{};
    XrFrameState anchor{XR_TYPE_FRAME_STATE};
    std::int64_t anchor_at{};
    std::int64_t anchor_offset{};
    XrTime virtual_time{};
    unsigned waits{},begun{};
    // Renewal discards a native cycle and Waits again. SteamVR with VRto3D on
    // a 165Hz 3D monitor then blocked ~81ms and returned an already expired
    // cycle on almost every renewal: 8-18 renewals per frame, 1-2 FPS. Two
    // such stalls in a row (no current renewal between them, within 2s) stop
    // renewal for this transport. Consumer-owned.
    static constexpr unsigned stalled_renewal_limit=2;
    static constexpr std::int64_t stalled_renewal_window=2'000'000'000;
    unsigned stalled_renewals{};
    std::int64_t last_stalled_renewal{};
    bool seeded{},running{};
    std::uint64_t stop_epoch{}; // mutex; unpublished optional owners cannot cross stop/start
    std::uint64_t sequence{},ready_serial{},copy_serial{},acquire_serial{};
    std::uint64_t clean_last_ready{},clean_prev_ready{};
    ID3D12CommandQueue* last_copy_queue{};
    std::size_t pending{},outstanding_reservations{};
    ComPtr<ID3D12Device> device12;
    ComPtr<ID3D12CommandQueue> queue12;
    ComPtr<ID3D12CommandQueue> producer_queue12;
    ComPtr<ID3D12CommandQueue> fg_copy_queue12;
    ComPtr<ID3D12Fence> ready12,copy12,acquired12;
    // Diagnostic-only timestamps on the existing copy list, read after its
    // existing fence. No extra submission/wait or change to queue ownership.
    ComPtr<ID3D12QueryHeap> copy_clock_heap;
    ComPtr<ID3D12Resource> copy_clock_readback;
    bool copy_clock_attempted{};
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    struct CopyBank {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        ComPtr<ID3D12QueryHeap> heap;
        ComPtr<ID3D12Resource> readback;
        bool clock_attempted{},busy{};
    };
    // Two command banks, NOT extra FIFO credits or a time reserve. A bank
    // becomes reusable only after its own GPU fence has actually completed.
    std::array<CopyBank,2> copy_banks;
    HANDLE copy_completion_event{CreateEventW(nullptr,FALSE,FALSE,nullptr)};
    bool pipelined_copy() const noexcept {return options.independent_pacing && d12();}
    bool d11_binding_handoff(const Packet& packet) const noexcept {
        return options.release_on_d11_binding_submit && packet.d11_copy==IndependentD3D11Copy::binding_context;
    }
    ComPtr<ID3D11Device5> device11;
    ComPtr<ID3D11DeviceContext4> context11;
    ComPtr<ID3D11Device5> delivery_device11;
    ComPtr<ID3D11DeviceContext4> delivery_context11;
    ComPtr<ID3D11Fence> ready11,copy11;
    HANDLE fence_event{CreateEventW(nullptr,FALSE,FALSE,nullptr)};
    HANDLE clean_lag_event{CreateEventW(nullptr,FALSE,FALSE,nullptr)};
    HANDLE independent_ready{CreateEventW(nullptr,FALSE,FALSE,nullptr)};
    int initialize_step{};
    HANDLE timer{CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,TIMER_ALL_ACCESS)};
    HANDLE wait_timer{CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,TIMER_ALL_ACCESS)};
    explicit Impl(Options input):options(std::move(input)),director_enabled(options.director_enabled),clean_bypass(options.clean_bypass),buffered(options.adaptive_buffer && options.capacity==3),stable_phase(options.capacity>=3) {
        ready_clock=options.native_frame_contract && options.native_wait_for_prepared;
        rife_handoff=options.native_frame_contract && options.native_rife_handoff;
        aer_optical_handoff=options.native_frame_contract && options.native_director_only && options.native_aer_optical_handoff;
        if(options.independent_pacing) {director_enabled=false;buffered=false;ready_clock=false;rife_handoff=false;aer_optical_handoff=false;options.capacity=xrfg::kIndependentOutputCredits;}
        requested_capacity=options.capacity;
        options.capacity=delivery_capacity(requested_capacity,options.director_enabled);stable_phase=options.capacity>=3;
    }
    std::size_t delivery_capacity(std::size_t requested,bool directed) const noexcept {
        // Director needs current delivery + prepared successor + producer credit.
        // Those are throughput resources, independent of the optional time reserve.
        if(options.native_director_only && directed && requested)
            return options.adaptive_buffer && requested==3?4:std::max(std::size_t{3},requested);
        return requested;
    }
    ~Impl(){if(copy_completion_event)CloseHandle(copy_completion_event);if(fence_event)CloseHandle(fence_event);if(clean_lag_event)CloseHandle(clean_lag_event);if(independent_ready)CloseHandle(independent_ready);if(timer)CloseHandle(timer);if(wait_timer)CloseHandle(wait_timer);}
    bool use_producer_copy_queue(const Packet& packet) const noexcept {
        if(!packet.clean_bypass || !options.independent_pacing || !d12() ||
           !producer_queue12 || producer_queue12.Get()==queue12.Get())return false;
        return std::none_of(packet.leases.begin(),packet.leases.end(),
            [](const auto& lease){return bool(lease.publication_fence);});
    }
    bool d12() const noexcept {return device12!=nullptr;}
    std::int64_t period(XrDuration fallback) {
        auto value=options.physical_period?options.physical_period():0;
        if(value>=2'000'000 && value<=50'000'000) {
            if(options.independent_pacing)independent_period=value;
            return value;
        }
        if(options.independent_pacing && (fallback<2'000'000 || fallback>50'000'000)) {
            const auto prior=independent_period.load();return prior?prior:11'111'111;
        }
        value=std::clamp<std::int64_t>(fallback,2'000'000,50'000'000);
        if(options.independent_pacing) {
            auto prior=independent_period.load();
            while((!prior || value<prior) && !independent_period.compare_exchange_weak(prior,value)){}
            return prior?std::min(prior,value):value;
        }
        return value;
    }
    // Trace 44: a frame call refused as out of order. code 1 End without a
    // begun frame (a = thread, b = waits), 2 End reservation not this
    // thread's (b = bits), 3 begun frame gone before the End (a = thread,
    // b = waits), 4 a layer's swapchain has no released image or that image
    // is acquired again (a = swapchain, b = released index, -1 none),
    // 5 Begin without a Wait (a = thread, b = begun). Always logged.
    std::uintptr_t refused_lease{};std::int64_t refused_lease_state{};
    void refused_end(int code,std::uint64_t a,std::int64_t b) {
        if(options.trace)options.trace(44,static_cast<std::uint64_t>(code),static_cast<std::int64_t>(a),b);
    }
    void trace(int stage,std::uint64_t seq,std::int64_t hold=0) {
        if(tracing())options.trace(stage,seq,clock_ns(),hold);
    }
    bool tracing() const {return options.trace && (!options.trace_enabled || options.trace_enabled());}
    template<class Fence> HRESULT await(Fence* fence,std::uint64_t value,bool interruptible=true,HANDLE completion=nullptr) {
        if(!completion)completion=fence_event;
        if(!value)return S_OK;
        auto completed=fence->GetCompletedValue();
        if(completed==UINT64_MAX)return DXGI_ERROR_DEVICE_REMOVED;
        if(completed>=value)return S_OK;
        HRESULT result=fence->SetEventOnCompletion(value,completion);
        if(FAILED(result))return result;
        while(fence->GetCompletedValue()<value) {
            if(interruptible && stopping)return HRESULT_FROM_WIN32(ERROR_CANCELLED);
            if(fence->GetCompletedValue()==UINT64_MAX)return DXGI_ERROR_DEVICE_REMOVED;
            const auto waited=WaitForSingleObject(completion,5);
            if(waited!=WAIT_OBJECT_0 && waited!=WAIT_TIMEOUT)return E_FAIL;
        }
        return fence->GetCompletedValue()==UINT64_MAX?DXGI_ERROR_DEVICE_REMOVED:S_OK;
    }
    bool copy_clock_available(CopyBank* bank=nullptr) {
        auto& attempted=bank?bank->clock_attempted:copy_clock_attempted;
        auto& heap_out=bank?bank->heap:copy_clock_heap;
        auto& readback_out=bank?bank->readback:copy_clock_readback;
        if(attempted)return heap_out && readback_out;
        attempted=true;
        D3D12_QUERY_HEAP_DESC q{};q.Type=D3D12_QUERY_HEAP_TYPE_TIMESTAMP;q.Count=2;
        if(FAILED(device12->CreateQueryHeap(&q,IID_PPV_ARGS(&heap_out))))return false;
        D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC d{};d.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;d.Width=16;
        d.Height=d.DepthOrArraySize=d.MipLevels=d.SampleDesc.Count=1;d.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        return SUCCEEDED(device12->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&d,
            D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&readback_out)));
    }
    void report_copy_clock(std::uint64_t sequence,CopyBank* bank=nullptr,ID3D12CommandQueue* clock_queue=nullptr) {
        auto* readback=bank?bank->readback.Get():copy_clock_readback.Get();
        auto* const target_queue=clock_queue?clock_queue:queue12.Get();
        UINT64 gpu{},cpu{},frequency{};
        if(FAILED(target_queue->GetTimestampFrequency(&frequency)) || !frequency ||
            FAILED(target_queue->GetClockCalibration(&gpu,&cpu)))return;
        void* mapped{};D3D12_RANGE read{0,16},written{};
        if(FAILED(readback->Map(0,&read,&mapped)))return;
        const auto* stamps=static_cast<const UINT64*>(mapped);
        const auto first=stamps[0],last=stamps[1];readback->Unmap(0,&written);
        LARGE_INTEGER qpc{};QueryPerformanceFrequency(&qpc);
        const auto convert=[&](UINT64 value){return static_cast<std::int64_t>(
            static_cast<long double>(cpu)*1e9L/qpc.QuadPart+
            (static_cast<long double>(value)-gpu)*1e9L/frequency);};
        // Calibrated QPC start/end separates queue delay and CPU wakeup from
        // the actual GPU timeline. Elapsed GPU timestamps can include preemption.
        if(last>=first)options.trace(32,sequence,convert(first),convert(last));
    }
    bool sleep_until(std::int64_t target,std::int64_t fine_window,bool native_clock=false) {
        const auto selected_timer=native_clock?wait_timer:timer;
        for(;;) {
            if(stopping)return false;
            auto left=target-clock_ns();if(left<=0)return true;
            // Let the timer do the long wait, waking before the deadline.
            // Its positive wakeup jitter must not be added to EVERY period.
            // The final bounded window uses QPC/pause on this consumer only;
            // no producer, GPU or runtime-entry lock is held here.
            if(left<=fine_window){YieldProcessor();continue;}
            left=std::min<std::int64_t>(left-fine_window,5'000'000);
            LARGE_INTEGER due{};due.QuadPart=-std::max<std::int64_t>(1,(left+99)/100);
            if(selected_timer && SetWaitableTimer(selected_timer,&due,0,nullptr,nullptr,FALSE))WaitForSingleObject(selected_timer,10);
            else {std::unique_lock lock(mutex);changed.wait_for(lock,std::chrono::nanoseconds(left));}
        }
    }
    // V417 for the consumer: the producer's End already returned success, so
    // this frame is simply not shown. OpenComposite's SetSkyboxOverride sends
    // a loading quad that SteamVR refuses (Green Hell VR) and ignores that
    // refusal; latching it failed every later frame call of the session. A
    // failed End closed the frame (see trace 43 below), so nothing is ended
    // again. Trace 43, c=1: refused for its contents. kPrivateRefusedFrameLimit
    // in a row still fail the session. Consumer thread only.
    [[nodiscard]] XrResult drop_refused_frame(std::uint64_t sequence,XrResult result,bool content_time=false) {
        if(XR_SUCCEEDED(result))refused_frames=0;
        const bool refused=frame_content_refused(result) || (content_time && result==XR_ERROR_TIME_INVALID);
        if(!refused || ++refused_frames>=kPrivateRefusedFrameLimit)return result;
        if(options.trace)options.trace(43,sequence,static_cast<std::int64_t>(result),1);
        return XR_SUCCESS;
    }
    void fail(XrResult result,const char* site=nullptr) {
        {std::scoped_lock lock(mutex);if(XR_SUCCEEDED(failure)){failure=result;failure_site=site;}}
        trace(-1,static_cast<std::uint64_t>(-result));
        stopping=true;fifo->stop();changed.notify_all();SetEvent(independent_ready);
    }
    void retire(const std::shared_ptr<Packet>& packet, XrTime delivered_prediction = 0) {
        if(packet->capture_recording){two_frame_capture_finish_delivery_copy(packet->capture_token,E_ABORT);packet->capture_recording=false;}
        if(packet->capture_token)two_frame_capture_complete_delivery(packet->capture_token,XR_ERROR_RUNTIME_FAILURE,0,0,0,0,false);
        {std::scoped_lock lock(mutex);
         if(!options.independent_pacing)optical_wait_ordinals.erase(packet->accepted_ordinal);
         if(binding_write==packet->sequence)binding_write=0;
         for(auto& lease:packet->leases) {
             if(!packet->copy_owns_sources && !lease.source_released) {
                 if(lease.chain->images[lease.image].readers)--lease.chain->images[lease.image].readers;
                 lease.source_released=true;
             }
             if(lease.chain->consumers)--lease.chain->consumers;
         }
         for(auto& target:packet->targets) {
             if(target->users)--target->users;
             if(!target->users)if(auto chain=target->chain.lock()) {
                 auto& endpoint=destination(*chain);
                 if(!target->acquired) {
                     if(endpoint.pending_target==target)endpoint.pending_target.reset();
                     if(endpoint.latest_target==target)endpoint.latest_target.reset();
                 } else if(options.hold_shared_sink_until_end && target->released) {
                     // Runtimes like Pimax OpenXR recycle the just-released
                     // image index if Acquire runs before EndFrame consumes it. Hold
                     // pending_target until this packet retires after real.end().
                     if(endpoint.pending_target==target)endpoint.pending_target.reset();
                 }
             }
         }
         if(delivered_prediction>0){last_end_prediction=delivered_prediction;last_native_cycle_prediction=delivered_prediction;}
         if(pending)--pending;}
        if(!options.independent_pacing && std::exchange(packet->batch_credit,false))notify_output_retired(0);
        changed.notify_all();
    }
    // Optional UI is allowed to retain its last finished image. Never make
    // fresh eye pixels wait for a newer menu draw on the producer queue.
    // Called under mutex; acquire protects this image from producer reuse.
    std::optional<unsigned> completed_ui_image(Chain& chain) {
        for(unsigned i=0;i<chain.images.size();++i) {
            const auto& image=chain.images[i];
            if(!image.ui_publication || image.acquired ||
                (chain.completed_ui && image.ui_publication<=chain.images[*chain.completed_ui].ui_publication))continue;
            if(d12()) {
                const auto ready=ready12->GetCompletedValue();
                if(ready==UINT64_MAX || ready<image.ready12_value)continue;
            } else {
                const auto ready=ready11->GetCompletedValue();
                if(ready==UINT64_MAX || ready<image.ready11_value)continue;
            }
            if(image.publication_fence) {
                const auto published=image.publication_fence->GetCompletedValue();
                if(published==UINT64_MAX || published<image.publication_value)continue;
            }
            chain.completed_ui=i;
        }
        return chain.completed_ui;
    }
    XrResult lease(Packet& packet,XrSwapchain handle) {
        if(std::any_of(packet.leases.begin(),packet.leases.end(),[&](auto& x){return x.chain->handle==handle;}))return XR_SUCCESS;
        auto it=chains.find(handle);
        if(it==chains.end() || it->second->destroying)return XR_ERROR_HANDLE_INVALID;
        auto& chain=*it->second;
        const auto released=chain.optional_ui?completed_ui_image(chain):chain.released;
        if(chain.optional_ui && released!=chain.released && tracing())
            options.trace(102,xr_handle_bits(handle),chain.released?*chain.released+1:0,released?*released+1:0);
        if(!released || chain.images[*released].acquired) {
            // Trace 44 (refused End, code 4): this chain and why.
            refused_lease=xr_handle_bits(handle);
            refused_lease_state=!chain.released ? -1 : static_cast<std::int64_t>(*chain.released);
            return XR_ERROR_CALL_ORDER_INVALID;
        }
        packet.leases.push_back({it->second,*released,chain.images[*released].generation});
        packet.leases.back().publication_fence=chain.images[*released].publication_fence;
        packet.leases.back().publication_value=chain.images[*released].publication_value;
        if(chain.external_backing) {
            packet.leases.back().external_d12=chain.images[*released].d12;
            packet.leases.back().external_keepalive=chain.images[*released].external_keepalive;
        }
        if(options.d11_release_readiness && !d12())
            packet.ready=std::max(packet.ready,chain.images[*released].ready11_value);
        if(options.independent_pacing && d12())
            packet.ready=std::max(packet.ready,chain.images[*released].ready12_value);
        ++chain.consumers;
        ++chain.images[*released].readers;return XR_SUCCESS;
    }
    bool clean_subcap_active(std::int64_t now) const noexcept {
        return options.independent_pacing &&
            now < independent_clean_subcap_until_ns.load(std::memory_order_acquire);
    }
    bool passthrough_subcap_active(std::int64_t now) const noexcept {
        return options.independent_pacing &&
            now < independent_passthrough_subcap_until_ns.load(std::memory_order_acquire);
    }
    void note_independent_clean_starved_locked(std::int64_t now) {
        if(!options.independent_pacing ||
           independent_delivered_count.load(std::memory_order_relaxed)==0)return;
        if(clean_bypass.load(std::memory_order_acquire)) {
            independent_clean_subcap_until_ns.store(now+500'000'000LL,std::memory_order_release);
            changed.notify_all();
        } else if(passthrough_admission.load(std::memory_order_acquire)) {
            independent_passthrough_subcap_until_ns.store(now+500'000'000LL,std::memory_order_release);
            changed.notify_all();
        }
    }
    void note_independent_clean_starved(std::int64_t now) {
        if(!options.independent_pacing ||
           independent_delivered_count.load(std::memory_order_relaxed)==0)return;
        if(clean_bypass.load(std::memory_order_acquire)) {
            {std::scoped_lock lock(mutex);
             independent_clean_subcap_until_ns.store(now+500'000'000LL,std::memory_order_release);}
            changed.notify_all();
        } else if(passthrough_admission.load(std::memory_order_acquire)) {
            {std::scoped_lock lock(mutex);
             independent_passthrough_subcap_until_ns.store(now+500'000'000LL,std::memory_order_release);}
            changed.notify_all();
        }
    }
    void release_copied_sources(Packet& packet) {
        // Only the completed copy fence authorizes this transition.
        // Native End retires its own target and FIFO credit independently.
        std::vector<std::shared_ptr<void>> dropped_keepalives;
        {std::scoped_lock lock(mutex);
         for(auto& lease:packet.leases)if(!lease.source_released) {
             if(lease.chain->images[lease.image].readers)--lease.chain->images[lease.image].readers;
             lease.source_released=true;
             lease.external_d12.Reset();
             if(lease.external_keepalive)dropped_keepalives.push_back(std::move(lease.external_keepalive));
         }}
        dropped_keepalives.clear();
        changed.notify_all();
        if(tracing())trace(26,packet.sequence,static_cast<std::int64_t>(packet.leases.size()));
    }
    // Called under mutex. Every pointer submitted after EndFrame returns is
    // owned here. Unknown extension chains are refused, never borrowed.
    XrResult own(Packet& packet,const XrFrameEndInfo& source) {
        if(source.next || (source.layerCount && !source.layers))return XR_ERROR_VALIDATION_FAILURE;
        packet.info=source;packet.copies.reserve(source.layerCount);packet.layers.reserve(source.layerCount);
        auto take=[&](XrSwapchain h){return lease(packet,h);};
        auto valid_sub_image=[&](const XrSwapchainSubImage& sub)->bool {
            const auto& r=sub.imageRect;
            if(r.offset.x<0 || r.offset.y<0 || r.extent.width<=0 || r.extent.height<=0)return false;
            const auto found=chains.find(sub.swapchain);
            if(found==chains.end())return true;
            const auto& ci=found->second->info;
            const auto right=static_cast<std::uint64_t>(r.offset.x)+static_cast<std::uint64_t>(r.extent.width);
            const auto bottom=static_cast<std::uint64_t>(r.offset.y)+static_cast<std::uint64_t>(r.extent.height);
            return sub.imageArrayIndex<ci.arraySize && right<=ci.width && bottom<=ci.height;
        };
        for(unsigned i=0;i<source.layerCount;++i) {
            auto* header=source.layers[i];if(!header)return XR_ERROR_LAYER_INVALID;
            if(header->type==XR_TYPE_COMPOSITION_LAYER_QUAD) {
                const auto handle=reinterpret_cast<const XrCompositionLayerQuad*>(header)->subImage.swapchain;
                const auto found=chains.find(handle);
                // First draw may still be pending. Publish the scene now and
                // add this optional layer once an image has actually finished.
                if(found!=chains.end() && found->second->optional_ui && !completed_ui_image(*found->second)) {
                    if(tracing())options.trace(102,xr_handle_bits(handle),found->second->released?*found->second->released+1:0,0);
                    continue;
                }
            }
            if(header->type==XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                const auto* p=reinterpret_cast<const XrCompositionLayerProjection*>(header);
                if(!p->views || !p->viewCount)return XR_ERROR_LAYER_INVALID;
                bool valid_views=true;
                for(unsigned v=0;v<p->viewCount;++v) {
                    if(!valid_sub_image(p->views[v].subImage)){valid_views=false;break;}
                }
                if(!valid_views)continue;
            } else if(header->type==XR_TYPE_COMPOSITION_LAYER_QUAD) {
                if(!valid_sub_image(reinterpret_cast<const XrCompositionLayerQuad*>(header)->subImage))continue;
            } else if(header->type==XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR) {
                if(!valid_sub_image(reinterpret_cast<const XrCompositionLayerCylinderKHR*>(header)->subImage))continue;
            } else if(header->type==XR_TYPE_COMPOSITION_LAYER_EQUIRECT_KHR) {
                if(!valid_sub_image(reinterpret_cast<const XrCompositionLayerEquirectKHR*>(header)->subImage))continue;
            } else if(header->type==XR_TYPE_COMPOSITION_LAYER_EQUIRECT2_KHR) {
                if(!valid_sub_image(reinterpret_cast<const XrCompositionLayerEquirect2KHR*>(header)->subImage))continue;
            }
            packet.copies.emplace_back();auto& copy=packet.copies.back();
            if(header->next){auto* next=static_cast<const XrCompositionLayerColorScaleBiasKHR*>(header->next);
                if(next->type!=XR_TYPE_COMPOSITION_LAYER_COLOR_SCALE_BIAS_KHR || next->next)return XR_ERROR_LAYER_INVALID;
                copy.color_scale=*next;}
            XrResult result=XR_SUCCESS;
            switch(header->type) {
            case XR_TYPE_COMPOSITION_LAYER_PROJECTION: {
                auto p=*reinterpret_cast<const XrCompositionLayerProjection*>(header);
                if(!p.views || !p.viewCount)return XR_ERROR_LAYER_INVALID;
                copy.views.assign(p.views,p.views+p.viewCount);copy.depths.resize(p.viewCount);
                for(unsigned v=0;v<p.viewCount;++v) {
                    auto& view=copy.views[v];result=take(view.subImage.swapchain);if(XR_FAILED(result))return result;
                    if(view.next) {
                        auto* ext=static_cast<const XrCompositionLayerDepthInfoKHR*>(view.next);
                        if(ext->type!=XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR || ext->next)return XR_ERROR_LAYER_INVALID;
                        const auto depth_chain=chains.find(ext->subImage.swapchain);
                        if((depth_chain!=chains.end() &&
                            (depth_chain->second->unshared_d11_depth || depth_chain->second->local_only_depth)) ||
                           !valid_sub_image(ext->subImage)) {
                            view.next=nullptr;
                        } else {
                            copy.depths[v]=*ext;view.next=&copy.depths[v];
                            result=take(ext->subImage.swapchain);if(XR_FAILED(result))return result;
                        }
                    }
                }
                p.views=copy.views.data();copy.value=p;break;
            }
#define COPY_LAYER(tag,type,handle) case tag: {auto value=*reinterpret_cast<const type*>(header);result=take(value.handle);copy.value=value;break;}
            COPY_LAYER(XR_TYPE_COMPOSITION_LAYER_QUAD,XrCompositionLayerQuad,subImage.swapchain)
            COPY_LAYER(XR_TYPE_COMPOSITION_LAYER_CUBE_KHR,XrCompositionLayerCubeKHR,swapchain)
            COPY_LAYER(XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR,XrCompositionLayerCylinderKHR,subImage.swapchain)
            COPY_LAYER(XR_TYPE_COMPOSITION_LAYER_EQUIRECT_KHR,XrCompositionLayerEquirectKHR,subImage.swapchain)
            COPY_LAYER(XR_TYPE_COMPOSITION_LAYER_EQUIRECT2_KHR,XrCompositionLayerEquirect2KHR,subImage.swapchain)
#undef COPY_LAYER
            default:return XR_ERROR_LAYER_INVALID;
            }
            if(XR_FAILED(result))return result;
            if(copy.color_scale)std::visit([&](auto& layer){layer.next=&*copy.color_scale;},copy.value);
            packet.layers.push_back(copy.header());
        }
        packet.info.layerCount=static_cast<std::uint32_t>(packet.layers.size());
        packet.info.layers=packet.layers.empty()?nullptr:packet.layers.data();return XR_SUCCESS;
    }
    // The preparer may fill the next acquired real image while EndFrame uses
    // the previously released image. Keep that next image WAITED, unreleased:
    // release selects the image seen by EndFrame and belongs to FIFO delivery.
    // OpenXR permits only one successfully waited, unreleased image per chain.
    // Repeated immutable source images share their exact prepared generation.
    bool reserve_preparation(Packet& packet) {
        std::unique_lock lock(mutex);
        for(auto& lease:packet.leases) {
            auto chain=lease.chain;
            auto& endpoint=destination(*chain);
            // A simultaneous second eye/domain must never alias the same
            // last-released XR image. Pool keys are source-specific; reject an
            // invalid internal composition rather than silently overwrite it.
            if(std::any_of(packet.targets.begin(),packet.targets.end(),[&](auto& target) {
                auto owner=target->chain.lock();return owner && &destination(*owner)==&endpoint;
            }))return false;
            auto reusable=[&]{return endpoint.latest_target && (endpoint.latest_target->users ||
                    (chain->info.createFlags&XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT)) &&
                    endpoint.latest_target->chain.lock()==chain &&
                    endpoint.latest_target->source==lease.image &&
                    endpoint.latest_target->source_generation==lease.generation;};
            const auto expired=[&] {
                if(options.independent_pacing && expired_independent(packet))
                    packet.expired_by_director=true;
                return packet.expired_by_director.load();
            };
            const auto target_wait_started=tracing()?clock_ns():0;
            while(!stopping && (endpoint.replay_users || (endpoint.pending_target && !reusable())) && !expired()) {
                if(options.independent_pacing && packet.independent_due)changed.wait_for(lock,std::chrono::milliseconds(1));
                else changed.wait(lock);
            }
            if(target_wait_started)options.trace(87,packet.sequence,target_wait_started,clock_ns());
            if(stopping || expired())return false;
            auto target=endpoint.latest_target;
            if(!reusable()) {
                target=std::make_shared<PreparedTarget>();target->chain=chain;target->source=lease.image;
                target->source_generation=lease.generation;
                target->external_d12=lease.external_d12;
                endpoint.latest_target=endpoint.pending_target=target;
                std::erase_if(endpoint.retained_targets,[](auto& weak){return weak.expired();});
                endpoint.retained_targets.push_back(target);
                packet.copies_needed.push_back(target);
            }
            ++target->users;packet.targets.push_back(std::move(target));
        }
        if(std::none_of(packet.leases.begin(),packet.leases.end(),[](const auto& lease){return bool(lease.chain->publication);}))return true;
        // Metadata, rectangles, slices and poses remain the owned packet's;
        // only virtual generated handles are resolved at the native boundary.
        auto resolve=[&](XrSwapchain& handle) {
            const auto it=chains.find(handle);
            if(it!=chains.end())handle=destination(*it->second).handle;
        };
        for(auto& copy:packet.copies)std::visit([&](auto& layer) {
            using T=std::decay_t<decltype(layer)>;
            if constexpr(std::is_same_v<T,XrCompositionLayerProjection>) {
                for(auto& view:copy.views)resolve(view.subImage.swapchain);
                for(auto& depth:copy.depths)if(depth.type==XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR)
                    resolve(depth.subImage.swapchain);
            } else if constexpr(std::is_same_v<T,XrCompositionLayerCubeKHR>)resolve(layer.swapchain);
            else resolve(layer.subImage.swapchain);
        },copy.value);
        return true;
    }
    void begin_capture(Packet& packet) noexcept {
        if(!two_frame_capture_delivery_active() || packet.capture_token)return;
        if(std::none_of(packet.copies.begin(),packet.copies.end(),[](const auto& c){return std::holds_alternative<XrCompositionLayerProjection>(c.value);}))return;
        TwoFrameDelivery info;info.packet=packet.sequence;info.content_time=packet.content_time?packet.content_time:packet.info.displayTime;
        if(packet.delivery){info.kind=packet.delivery->synthetic?1:0;info.source_cycle=packet.delivery->capture_cycle;
            info.source_owner=packet.delivery->capture_owner;info.source_serial=packet.delivery->capture_serial;
            info.generated_index=packet.delivery->capture_generated_index;}
        packet.capture_token=two_frame_capture_claim_delivery(info);packet.capture_recording=packet.capture_token!=0;
    }
    void capture_views(Packet& packet,ID3D12GraphicsCommandList* commands) noexcept {
        if(!packet.capture_token)return;
        for(std::size_t layer=0;layer<packet.copies.size();++layer){
            const auto& copy=packet.copies[layer];if(!std::holds_alternative<XrCompositionLayerProjection>(copy.value))continue;
            for(std::size_t v=0;v<copy.views.size();++v){
                const auto& view=copy.views[v];
                for(auto& target:packet.targets){
                    auto chain=target->chain.lock();if(!chain)continue;auto& endpoint=destination(*chain);
                    if(view.subImage.swapchain!=endpoint.handle)continue;
                    TwoFrameDeliveryView info;info.token=packet.capture_token;info.layer=static_cast<unsigned>(layer);info.view=static_cast<unsigned>(v);
                    info.virtual_chain=xr_handle_bits(chain->handle);info.native_chain=xr_handle_bits(endpoint.handle);
                    info.generation=target->source_generation;info.source_index=target->source;info.native_index=target->index;info.slice=view.subImage.imageArrayIndex;
                    info.pose={view.pose.position.x,view.pose.position.y,view.pose.position.z,view.pose.orientation.x,view.pose.orientation.y,view.pose.orientation.z,view.pose.orientation.w};
                    info.fov={view.fov.angleLeft,view.fov.angleRight,view.fov.angleUp,view.fov.angleDown};
                    info.rect={view.subImage.imageRect.offset.x,view.subImage.imageRect.offset.y,view.subImage.imageRect.extent.width,view.subImage.imageRect.extent.height};
                    // Record native reads only with this packet's own writes.
                    // A repeated target can already be released by its owner.
                    const bool owned_copy=std::find(packet.copies_needed.begin(),packet.copies_needed.end(),target)!=packet.copies_needed.end() &&
                        target->waited;
                    auto* image=commands && owned_copy && target->index<endpoint.real12.size()?endpoint.real12[target->index].Get():nullptr;
                    if(!commands && context11 && owned_copy && target->index<endpoint.real11.size())
                        two_frame_capture_delivery_view_d3d11(info,delivery_context11.Get(),endpoint.real11[target->index].Get());
                    else two_frame_capture_delivery_view(info,device12.Get(),commands,image,native_image_state(endpoint));
                    break;
                }
            }
        }
    }
    void finish_capture_copy(Packet& packet,HRESULT result) noexcept {
        if(packet.capture_recording){two_frame_capture_finish_delivery_copy(packet.capture_token,result);packet.capture_recording=false;}
    }
    void observe_capture(Packet& packet,const XrFrameEndInfo& end,XrResult result,std::int64_t entered,std::int64_t returned) noexcept {
        if(options.independent_pacing && result==XR_SUCCESS)
            trace_hud_geometry(&end,1,xr_handle_bits(options.real.session));
        if(packet.capture_token)two_frame_capture_complete_delivery(packet.capture_token,result,end.layerCount,end.displayTime,entered,returned,
            packet.delivery && packet.delivery->synthetic_confirmed.load(std::memory_order_acquire));
    }
    XrResult wait_for_previous_binding_end(Packet& packet) {
        if(!options.release_on_d11_binding_submit)return XR_SUCCESS;
        std::unique_lock lock(mutex);
        const auto previous=binding_write;
        if(!previous)return XR_SUCCESS;
        // Acquire and WaitImage may look ahead. Keep later copies off the
        // binding context until native End has handed off the older image.
        // Otherwise a runtime fence on that context can cover both packets.
        const auto started=clock_ns();
        changed.wait(lock,[&]{return stopping || binding_write!=previous;});
        if(stopping)return XR_ERROR_SESSION_NOT_RUNNING;
        lock.unlock();
        const auto elapsed=clock_ns()-started;
        packet.binding_wait=elapsed;
        packet.reserved_at+=elapsed; // our ordering constraint is not input lateness
        if(tracing())options.trace(111,packet.sequence,previous,elapsed);
        return XR_SUCCESS;
    }
    void finish_binding_end(const Packet& packet) {
        if(!d11_binding_handoff(packet))return;
        {
            std::scoped_lock lock(mutex);
            if(binding_write!=packet.sequence)return;
            binding_write=0;
        }
        changed.notify_all();
    }
    XrResult publish(Packet& packet) {
        const bool diagnostic=tracing();
        std::vector<std::shared_ptr<PreparedTarget>> targets;
        targets.reserve(packet.copies_needed.size());
        XrResult result=XR_SUCCESS;
        for(auto& target:packet.copies_needed) {
            if(stopping){result=XR_ERROR_SESSION_NOT_RUNNING;break;}
            auto chain=target->chain.lock();if(!chain){result=XR_ERROR_HANDLE_INVALID;break;}
            auto& endpoint=destination(*chain);
            unsigned index{};XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
            result=options.real.acquire(endpoint.handle,&acquire,&index);if(XR_FAILED(result))break;
            target->index=index;target->acquired=true;
            XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};wait.timeout=XR_INFINITE_DURATION;
            result=options.real.wait_image(endpoint.handle,&wait);if(XR_FAILED(result))break;
            target->waited=true;
            if(diagnostic && options.release_on_binding_queue_submit)
                options.trace(91,packet.sequence,xr_handle_bits(endpoint.handle),index);
            // A runtime may return the same physical image that an earlier
            // released generation still needs for EndFrame (including repeats).
            // Only that actual alias waits; different real indices keep their
            // preparation independent of all older presentation leases.
            {std::unique_lock lock(mutex);
             auto available=[&]{return std::none_of(endpoint.retained_targets.begin(),endpoint.retained_targets.end(),[&](auto& weak){
                 auto other=weak.lock();return other && other!=target && other->users && other->acquired && other->index==index;});};
             changed.wait(lock,[&]{return stopping || available();});
             if(!available()){result=XR_ERROR_SESSION_NOT_RUNNING;break;}}
            targets.push_back(target);
            // Finish safe, already-waited targets even when cancellation arrived
            // during native WaitImage. A static target must be copied before its
            // one permitted Release; it cannot be acquired again on restart.
            if(stopping){result=XR_ERROR_SESSION_NOT_RUNNING;break;}
        }
        if(diagnostic)trace(12,packet.sequence);
        if(!targets.empty()) {
            const auto ordered=wait_for_previous_binding_end(packet);
            if(XR_FAILED(ordered))return ordered; // stop() balances already-acquired images
            std::scoped_lock gpu(copy_mutex);
            begin_capture(packet);
            auto copy_started=clock_ns();
            HRESULT copied=S_OK;
            if(d12()) {
                CopyBank* bank=nullptr;
                if(pipelined_copy()) {
                    std::unique_lock lock(mutex);
                    changed.wait(lock,[&]{return std::any_of(copy_banks.begin(),copy_banks.end(),[](const auto& b){return !b.busy;});});
                    // Already acquired/waited targets still need their safe copy
                    // during cancellation, just as in the synchronous path.
                    auto it=std::find_if(copy_banks.begin(),copy_banks.end(),[](const auto& b){return !b.busy;});
                    bank=&*it;bank->busy=true;packet.copy_bank=static_cast<unsigned>(it-copy_banks.begin());
                    // Waiting for a command bank is our own backlog, not input
                    // jitter to feed back into the automatic time reserve.
                    const auto acquired_at=clock_ns();
                    packet.reserved_at+=acquired_at-copy_started;copy_started=acquired_at;
                }
                auto& command_allocator=bank?bank->allocator:allocator;
                auto& commands=bank?bank->list:list;
                copied=command_allocator->Reset();if(SUCCEEDED(copied))copied=commands->Reset(command_allocator.Get(),nullptr);
                const bool measure=diagnostic && copy_clock_available(bank);
                auto* query_heap=bank?bank->heap.Get():copy_clock_heap.Get();
                auto* query_readback=bank?bank->readback.Get():copy_clock_readback.Get();
                if(SUCCEEDED(copied) && measure)commands->EndQuery(query_heap,D3D12_QUERY_TYPE_TIMESTAMP,0);
                for(auto& target:targets) {
                    if(FAILED(copied))break;
                    auto owner=target->chain.lock();if(!owner){copied=E_INVALIDARG;break;}
                    auto& chain=*owner;auto& endpoint=destination(chain);auto& image=chain.images[target->source];
                    ID3D12Resource* const src_d12=target->external_d12?target->external_d12.Get():image.d12.Get();
                    if(!src_d12 || target->index>=endpoint.real12.size()){copied=E_INVALIDARG;break;}
                    const auto state=chain.image_state;
                    const auto native_state=native_image_state(endpoint);
                    D3D12_RESOURCE_BARRIER barriers[2]{};
                    for(auto& b:barriers){b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;b.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;}
                    barriers[0].Transition.pResource=src_d12;barriers[0].Transition.StateBefore=state;barriers[0].Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_SOURCE;
                    barriers[1].Transition.pResource=endpoint.real12[target->index].Get();barriers[1].Transition.StateBefore=native_state;barriers[1].Transition.StateAfter=D3D12_RESOURCE_STATE_COPY_DEST;
                    commands->ResourceBarrier(2,barriers);
                    const UINT dst_mips=endpoint.real12[target->index]->GetDesc().MipLevels;
                    const UINT src_mips=src_d12->GetDesc().MipLevels;
                    if(dst_mips==src_mips) {
                        commands->CopyResource(endpoint.real12[target->index].Get(),src_d12);
                    } else {
                        const UINT slices=std::max(1U,chain.info.arraySize);
                        for(UINT slice=0;slice<slices;++slice) {
                            D3D12_TEXTURE_COPY_LOCATION dst{};
                            dst.pResource=endpoint.real12[target->index].Get();
                            dst.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                            dst.SubresourceIndex=slice*dst_mips;
                            D3D12_TEXTURE_COPY_LOCATION src{};
                            src.pResource=src_d12;
                            src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                            src.SubresourceIndex=slice*src_mips;
                            commands->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
                        }
                    }
                    for(auto& b:barriers)std::swap(b.Transition.StateBefore,b.Transition.StateAfter);commands->ResourceBarrier(2,barriers);
                }
                if(SUCCEEDED(copied))capture_views(packet,commands.Get());
                if(SUCCEEDED(copied) && measure) {
                    commands->EndQuery(query_heap,D3D12_QUERY_TYPE_TIMESTAMP,1);
                    commands->ResolveQueryData(query_heap,D3D12_QUERY_TYPE_TIMESTAMP,0,2,query_readback,0);
                }
                auto* const copy_queue=packet.used_producer_copy
                    ? producer_queue12.Get()
                    : (fg_copy_queue12?fg_copy_queue12.Get():queue12.Get());
                if(SUCCEEDED(copied))copied=commands->Close();
                if(SUCCEEDED(copied) && last_copy_queue && last_copy_queue!=copy_queue && copy_serial)
                    copied=await(copy12.Get(),copy_serial,false);
                // xrWaitSwapchainImage makes the native image writable on the XR
                // binding queue. Carry that ordering to the queue that writes it.
                // Use a separate timeline under copy_mutex for this direction.
                if(SUCCEEDED(copied) && copy_queue!=queue12.Get()) {
                    const auto ticket=++acquire_serial;
                    copied=queue12->Signal(acquired12.Get(),ticket);
                    if(SUCCEEDED(copied))copied=copy_queue->Wait(acquired12.Get(),ticket);
                }
                if(SUCCEEDED(copied)){ID3D12CommandList* lists[]={commands.Get()};copy_queue->ExecuteCommandLists(1,lists);
                    if(packet.capture_token)two_frame_capture_submission(copy_queue,1,lists);
                    copied=copy_queue->Signal(copy12.Get(),copy_serial+1);
                    if(SUCCEEDED(copied)){
                        ++copy_serial;last_copy_queue=copy_queue;
                        // Order the runtime binding queue after any copy executed on a
                        // different queue (producer_queue12 clean_bypass or fg_copy_queue12)
                        // on the GPU without a CPU fence round-trip.
                        if(copy_queue!=queue12.Get())
                            copied=queue12->Wait(copy12.Get(),copy_serial);
                    }}
                if(bank && SUCCEEDED(copied)) {
                    packet.copy_value=copy_serial;packet.copy_started=copy_started;packet.measure_copy=measure;
                    if(diagnostic)options.trace(89,packet.sequence,static_cast<std::int64_t>(copy_serial),static_cast<std::int64_t>(copy12->GetCompletedValue()));
                }
                finish_capture_copy(packet,copied);
                if(diagnostic)trace(13,packet.sequence);
                if(bank && XR_FAILED(result) && SUCCEEDED(copied)) {
                    // A partial native-acquire failure still owns these GPU
                    // reads. Finish them before returning a failed packet.
                    copied=await(copy12.Get(),packet.copy_value,false);
                    if(SUCCEEDED(copied) && measure)report_copy_clock(packet.sequence,bank,copy_queue);
                    {std::scoped_lock lock(mutex);bank->busy=false;packet.copy_bank=2;}
                    packet.copy_value=0;changed.notify_all();
                } else if(!bank) {
                    if(SUCCEEDED(copied))copied=await(copy12.Get(),copy_serial,false);
                    if(SUCCEEDED(copied) && measure)report_copy_clock(packet.sequence,nullptr,copy_queue);
                } else if(FAILED(copied)) {
                    {std::scoped_lock lock(mutex);bank->busy=false;packet.copy_bank=2;}
                    changed.notify_all();
                }
            } else {
                for(auto& target:targets) {
                    auto owner=target->chain.lock();if(!owner){copied=E_INVALIDARG;break;}
                    auto& chain=*owner;auto& endpoint=destination(chain);
                    if(target->index>=endpoint.real11.size()){copied=E_INVALIDARG;break;}
                    auto& image=chain.images[target->source];
                    if(delivery_device11.Get()!=device11.Get() && !image.delivery11) {
                        copied=open_d11_delivery_image(image.d11.Get(),delivery_device11.Get(),&image.delivery11,chain.d11_output_owner.Get());
                        if(FAILED(copied))break;
                    }
                    auto* const src11=image.delivery11?image.delivery11.Get():image.d11.Get();
                    D3D11_TEXTURE2D_DESC dst_desc{},src_desc{};
                    endpoint.real11[target->index]->GetDesc(&dst_desc);
                    src11->GetDesc(&src_desc);
                    if(dst_desc.MipLevels==src_desc.MipLevels) {
                        delivery_context11->CopyResource(endpoint.real11[target->index].Get(),src11);
                    } else {
                        const UINT slices=std::max(1U,chain.info.arraySize);
                        for(UINT slice=0;slice<slices;++slice) {
                            delivery_context11->CopySubresourceRegion(
                                endpoint.real11[target->index].Get(),
                                D3D11CalcSubresource(0,slice,dst_desc.MipLevels),
                                0,0,0,
                                src11,
                                D3D11CalcSubresource(0,slice,src_desc.MipLevels),
                                nullptr);
                        }
                    }
                }
                if(SUCCEEDED(copied))capture_views(packet,nullptr); // F8 only, on this existing D11 copy owner thread
                if(SUCCEEDED(copied)){copied=delivery_context11->Signal(copy11.Get(),copy_serial+1);if(SUCCEEDED(copied))++copy_serial;}
                delivery_context11->Flush();if(diagnostic)trace(13,packet.sequence);
                finish_capture_copy(packet,copied);
                if(SUCCEEDED(copied)) {
                    if(options.pipeline_d11_pair_copies && packet.d11_copy!=IndependentD3D11Copy::synchronous && XR_SUCCEEDED(result)) {
                        packet.copy_value=copy_serial;packet.copy_started=copy_started;
                    } else copied=await(copy11.Get(),copy_serial,false);
                }
            }
            if(!packet.copy_value) {
                const auto elapsed=clock_ns()-copy_started;packet.work_ns+=elapsed;
                if(!options.independent_pacing)packet.copy_ns+=elapsed;
                if(diagnostic)trace(14,packet.sequence);
                if(SUCCEEDED(copied))for(auto& target:targets)target->ready_for_release=true;
            }
            if(XR_SUCCEEDED(result))result=xr(copied);
        }else{begin_capture(packet);capture_views(packet,nullptr);finish_capture_copy(packet,S_OK);}
        return result;
    }
    XrResult release_prepared(Packet& packet) {
        for(auto& target:packet.targets)if(!target->released) {
            auto chain=target->chain.lock();if(!chain || !target->waited || !target->ready_for_release)return XR_ERROR_CALL_ORDER_INVALID;
            auto& endpoint=destination(*chain);
            XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            const auto result=options.real.release(endpoint.handle,&release);if(XR_FAILED(result))return result;
            {std::scoped_lock lock(mutex);target->released=true;++endpoint.release_serial;
             if(!options.hold_shared_sink_until_end && endpoint.pending_target==target)endpoint.pending_target.reset();}
            changed.notify_all();
        }
        return XR_SUCCESS;
    }
    void retire_expired(const std::shared_ptr<Packet>& packet) {
        const auto at=clock_ns();
        if(!packet->deadline_observed.exchange(true)) {
            std::scoped_lock lock(mutex);
            // Learn only when its GPU/source readiness is known. Our FIFO and
            // native target ownership must not purchase more expiry allowance.
            const auto available=packet->source_ready_at.load(std::memory_order_acquire);
            if(available)independent_misses.push_back({packet->independent_due,available,packet->recovery,d11_binding_handoff(*packet)});
        }
        if(packet->delivery)packet->delivery->discarded();
        ++independent_expired_count;
        if(options.trace){options.trace(66,packet->sequence,packet->independent_due,at);
            options.trace(69,packet->sequence,packet->prepared_at,packet->independent_available_at);}
        retire(packet);fifo->retire();
    }
    // Unflagged packets, including bypass on a live switch, keep their place
    // behind any older asynchronous D3D11 copy.
    bool queue_d11_completion(std::shared_ptr<Packet>& packet) {
        if(d12() || !options.pipeline_d11_pair_copies)return false;
        {
            std::scoped_lock lock(mutex);
            if(!d11_deferred_publications && (!packet->copy_value || d11_binding_handoff(*packet)))return false;
            copying.push_back(std::move(packet));
            ++d11_deferred_publications;
        }
        changed.notify_all();
        return true;
    }
    void prepare() noexcept {
        try {
            while(!stopping) {
                auto entry=fifo->pop();if(!entry)break;auto packet=std::move(*entry);
                if(options.independent_pacing){std::scoped_lock lock(mutex);independent_preparing=packet;}
                const bool producer_copy=use_producer_copy_queue(*packet);
                HRESULT ready=S_OK;
                if(producer_copy) {
                    // Clean passthrough copy executes on producer_queue12 itself,
                    // strictly ordered after the game's render on the same FIFO
                    // queue without a cross-queue CPU fence round-trip or WDDM
                    // HIGH-priority preemption. complete_copies() awaits copy12
                    // before releasing the native target to the runtime.
                    packet->used_producer_copy=true;
                } else {
                    bool source_pending=d12()?ready12->GetCompletedValue()<packet->ready:
                        ready11->GetCompletedValue()<packet->ready;
                    const auto source_wait_enter=clock_ns();
                    ready=d12()?await(ready12.Get(),packet->ready):await(ready11.Get(),packet->ready);
                    for(const auto& lease:packet->leases)if(SUCCEEDED(ready) && lease.publication_fence) {
                        source_pending|=lease.publication_fence->GetCompletedValue()<lease.publication_value;
                        ready=await(lease.publication_fence.Get(),lease.publication_value);
                    }
                    // A source already complete when dequeued may have spent time
                    // behind a real-chain lease. Do not mistake that backlog for
                    // input jitter and add refill delay on every prepared image.
                    const auto ready_at=source_pending?clock_ns():packet->accepted_at;
                    packet->source_ready_at.store(ready_at,std::memory_order_release);
                    packet->source_ready.store(true,std::memory_order_release);
                    if(source_pending)packet->work_ns=std::max(std::int64_t{},ready_at-source_wait_enter);
                    if(tracing())options.trace(10,packet->sequence,ready_at,source_pending?1:0);
                }
                if(SUCCEEDED(ready) && options.independent_pacing &&
                    (packet->expired_by_director.load() || expired_independent(*packet))) {
                    // Final consumer expired this packet while GPU source reads
                    // were pending. Their completion now makes retirement safe;
                    // avoid acquiring/copying a native image which cannot show.
                    retire_expired(packet);continue;
                }
                if(FAILED(ready) || !reserve_preparation(*packet)) {
                    if(SUCCEEDED(ready) && packet->expired_by_director.load()) {retire_expired(packet);continue;}
                    if(!stopping)fail(XR_ERROR_RUNTIME_FAILURE,FAILED(ready)?"prepare_ready":"prepare_reserve");
                    retire(packet);fifo->retire();break;
                }
                const auto reserved_at=clock_ns();packet->reserved_at=reserved_at;
                trace(4,packet->sequence);
                const auto result=publish(*packet);
                if(XR_FAILED(result)) {if(!stopping)fail(result,"prepare_publish");retire(packet);fifo->retire();break;}
                if(pipelined_copy() && (!options.release_on_binding_queue_submit || packet->used_producer_copy)) {
                    {std::scoped_lock lock(mutex);copying.push_back(std::move(packet));}
                    changed.notify_all();
                } else if(queue_d11_completion(packet)) {
                    continue;
                } else if(packet->copy_value) {
                    // The native D3D12 queue or flushed D3D11 immediate context
                    // belongs to this XR binding. Transfer native ownership
                    // while the completion worker still protects our sources.
                    for(auto& target:packet->copies_needed)target->ready_for_release=true;
                    packet->copy_owns_sources=true;
                    {
                        std::scoped_lock lock(mutex);
                        if(d11_binding_handoff(*packet))binding_write=packet->sequence;
                        copying.push_back(packet);
                    }
                    trace(90,packet->sequence,packet->copy_value);
                    enqueue_prepared(std::move(packet));
                } else finish_preparation(std::move(packet));
            }
        } catch(...) {if(!stopping)fail(XR_ERROR_RUNTIME_FAILURE,"prepare_exception");}
        {std::scoped_lock lock(mutex);preparer_done=true;}
        changed.notify_all();
    }
    void finish_preparation(std::shared_ptr<Packet> packet) {
        release_copied_sources(*packet);
        trace(5,packet->sequence);
        enqueue_prepared(std::move(packet));
    }
    void enqueue_prepared(std::shared_ptr<Packet> packet) {
        packet->prepared_at=clock_ns();
        // Native target acquisition and final-copy queue residence are delivery
        // costs, not recurring producer lateness. Counting them here trains
        // startup backpressure into future stale-frame tolerance.
        packet->independent_available_at=packet->source_ready_at.load(std::memory_order_acquire);
        {std::scoped_lock lock(mutex);prepared.push_back(std::move(packet));}
        changed.notify_all();
        if(options.independent_pacing)SetEvent(independent_ready);
    }
    void complete_copies() noexcept {
        for(;;) {
            std::shared_ptr<Packet> packet;
            {std::unique_lock lock(mutex);
             changed.wait(lock,[&]{return preparer_done || !copying.empty();});
             if(copying.empty())break;
             packet=std::move(copying.front());copying.pop_front();copy_completion_active=true;}
            const bool d11_deferred=!d12() && !packet->copy_owns_sources;
            // This event belongs ONLY to the completer. The preparer may be
            // waiting concurrently on a different source/publication fence.
            const HRESULT completed=!packet->copy_value
                ? ((packet->used_producer_copy && packet->ready && d12())
                    ? await(ready12.Get(),packet->ready,false,copy_completion_event)
                    : S_OK)
                : d12()
                    ? await(copy12.Get(),packet->copy_value,false,copy_completion_event)
                    : await(copy11.Get(),packet->copy_value,false,copy_completion_event);
            if(SUCCEEDED(completed) && packet->used_producer_copy) {
                const auto ready_at=clock_ns();
                packet->source_ready_at.store(ready_at,std::memory_order_release);
                packet->source_ready.store(true,std::memory_order_release);
                if(tracing())options.trace(10,packet->sequence,ready_at,1);
            }
            if(SUCCEEDED(completed) && packet->copy_owns_sources)packet->copy_completed_at=clock_ns();
            try {
                if(packet->copy_bank<copy_banks.size()) {
                    auto& bank=copy_banks[packet->copy_bank];
                    if(SUCCEEDED(completed)) {
                        if(packet->measure_copy)report_copy_clock(packet->sequence,&bank,
                            packet->used_producer_copy?producer_queue12.Get():(fg_copy_queue12?fg_copy_queue12.Get():queue12.Get()));
                        if(packet->copy_owns_sources) {
                            release_copied_sources(*packet);
                            trace(5,packet->sequence);
                        } else {
                            for(auto& target:packet->copies_needed)target->ready_for_release=true;
                        }
                    }
                    if(!packet->copy_owns_sources)packet->work_ns+=clock_ns()-packet->copy_started;
                    if(tracing())trace(14,packet->sequence);
                    {std::scoped_lock lock(mutex);bank.busy=false;}
                    changed.notify_all();
                } else if(!d12() && packet->copy_value) {
                    packet->work_ns+=clock_ns()-packet->copy_started;
                    if(tracing())trace(14,packet->sequence);
                    if(SUCCEEDED(completed)) {
                        if(packet->copy_owns_sources) {
                            release_copied_sources(*packet);
                            trace(5,packet->sequence);
                        } else {
                            for(auto& target:packet->copies_needed)target->ready_for_release=true;
                        }
                    }
                }
                if(FAILED(completed) || stopping) {
                    if(FAILED(completed) && !stopping)fail(xr(completed),"copy_complete");
                    if(!packet->copy_owns_sources){retire(packet);fifo->retire();}
                } else if(!packet->copy_owns_sources)finish_preparation(std::move(packet));
            }catch(...) {
                if(packet && packet->copy_bank<copy_banks.size()) {
                    {std::scoped_lock lock(mutex);copy_banks[packet->copy_bank].busy=false;}
                    changed.notify_all();
                }
                if(!stopping)fail(XR_ERROR_RUNTIME_FAILURE,"copy_exception");
                if(packet && !packet->copy_owns_sources){retire(packet);fifo->retire();}
            }
            {std::scoped_lock lock(mutex);copy_completion_active=false;
             if(d11_deferred)--d11_deferred_publications;}
            changed.notify_all();
        }
    }
    XrResult real_wait(XrFrameState& prediction) {
        XrFrameWaitInfo wait{XR_TYPE_FRAME_WAIT_INFO};
        auto result=options.real.wait(options.real.session,&wait,&prediction);
        if(XR_SUCCEEDED(result)) {
            const auto now=clock_ns();
            std::scoped_lock lock(mutex);
            const auto interval=period(prediction.predictedDisplayPeriod);
            const auto raw_offset=prediction.predictedDisplayTime-now;
            anchor_offset=options.independent_pacing
                ? smooth_independent_anchor_offset(anchor_offset,raw_offset,interval,seeded)
                : raw_offset;
            anchor=prediction;anchor.next=nullptr;anchor_at=now;seeded=true;changed.notify_all();
        }
        return result;
    }
    bool post_wait(std::int64_t target,bool needs_input=true) {
        {std::scoped_lock lock(mutex);
         if(stopping || wait_job || wait_active || wait_result)return false;
         wait_job=WaitJob{target,needs_input?++content_wait_jobs:0};}
        changed.notify_all();return true;
    }
    std::optional<WaitResult> take_wait() {
        std::unique_lock lock(mutex);changed.wait(lock,[&]{return stopping || wait_result.has_value();});
        if(stopping)return {};
        auto result=std::move(wait_result);wait_result.reset();return result;
    }
    void wait_loop() noexcept {
        RifeHandoffSchedule rife_slots;
        std::uint64_t independent_wait_ordinal{};
        try {for(;;) {
            WaitJob job;
            std::shared_ptr<Packet> phase_packet;
            {std::unique_lock lock(mutex);changed.wait(lock,[&]{return stopping ||
                (wait_job && (!options.independent_pacing || independent_frame_requested) && (wait_job->accepted_ordinal==0 ||
                    (ready_clock.load() ? (!prepared.empty() || (!options.independent_pacing && optical_wait_ordinals.contains(wait_job->accepted_ordinal))) :
                     (director_enabled.load() || buffered.load()) ? accepted_packets>=wait_job->accepted_ordinal : !prepared.empty())));});
             if(stopping)break;job=*wait_job;wait_job.reset();wait_active=true;
             if(!options.independent_pacing)optical_wait_ordinals.erase(job.accepted_ordinal);
             if(job.accepted_ordinal && !prepared.empty() && prepared.front()->rife_handoff)phase_packet=prepared.front();}
            WaitResult result;
            if(phase_packet){
                const auto physical=period(0);
                const auto gate=rife_gate_period.load()==physical?rife_gate_at.load():0;
                if(auto target=rife_slots.claim(physical,gate,clock_ns())){
                    job.target=std::max(job.target,target->entry);result.handoff=target->handoff;
                    result.packet=phase_packet->sequence;result.slot=target->slot;
                }
            }
            if(!sleep_until(job.target,1'250'000,true)) {
                std::scoped_lock lock(mutex);wait_active=false;break;
            }
            result.entered=clock_ns();
            try {result.result=real_wait(result.prediction);}
            catch(...) {result.result=XR_ERROR_RUNTIME_FAILURE;}
            result.returned=clock_ns();
            if(options.independent_pacing && options.trace)try {
                options.trace(86,++independent_wait_ordinal,result.entered,result.returned);
            }catch(...) {}
            // Optional logging must not turn a successful native Wait into an
            // unbalanced failed clock if an observer callback itself throws.
            try {if(tracing())options.trace(18,job.accepted_ordinal,result.entered,GetCurrentThreadId());}catch(...) {}
            {std::scoped_lock lock(mutex);wait_active=false;wait_result=std::move(result);}
            changed.notify_all();
        }} catch(...) {
            WaitResult result;result.result=XR_ERROR_RUNTIME_FAILURE;
            {std::scoped_lock lock(mutex);wait_active=false;wait_result=result;wait_job.reset();}
            changed.notify_all();
        }
    }
    std::optional<std::int64_t> prediction_qpc(const XrFrameState& prediction) {
        if(options.real.to_qpc) {
            LARGE_INTEGER target{},frequency{};QueryPerformanceFrequency(&frequency);
            if(XR_SUCCEEDED(options.real.to_qpc(options.real.instance,prediction.predictedDisplayTime,&target))) {
                return target.QuadPart/frequency.QuadPart*1'000'000'000LL+
                    target.QuadPart%frequency.QuadPart*1'000'000'000LL/frequency.QuadPart;
            }
        }
        return {};
    }
    bool renewals_stalled() const noexcept {return stalled_renewals>=stalled_renewal_limit;}
    // Bound each packet's clock-only retry phase even when the runtime returns
    // rapidly with an expired prediction. Never discard its prepared images.
    bool renewal_budget_exhausted(unsigned renewed,std::int64_t started,std::uint64_t sequence,const XrFrameState& prediction) {
        const auto at=prediction_qpc(prediction);
        if(!at || *at>clock_ns())return false;
        if(!renewed || (renewed<8 && clock_ns()-started<100'000'000))return false;
        if(options.trace)options.trace(56,sequence,clock_ns()-started,renewed);
        return true;
    }
    // True for a replacement Wait/Begin that consumed 4+ refreshes and left
    // its prediction expired after Begin: deliver this packet on it. A
    // normal SteamVR hitch returns late but current, and resets the count.
    bool renewal_stalled(const WaitResult& fresh,std::int64_t physical,std::uint64_t sequence,std::int64_t completed) {
        const auto at=prediction_qpc(fresh.prediction);
        if(!at || physical<=0)return false;
        if(*at>fresh.returned) {
            // Preserve the established Wait-recovery reset. A subsequent slow
            // Begin escapes this packet without altering the Wait-stall latch.
            stalled_renewals=0;
            if(*at<=completed && completed-fresh.returned>4*physical) {
                if(options.trace)options.trace(56,sequence,completed-fresh.returned,1);
                return true;
            }
            return false;
        }
        const auto blocked=fresh.returned-fresh.entered;
        if(blocked<=4*physical)return false;
        if(fresh.returned-last_stalled_renewal>stalled_renewal_window)stalled_renewals=0;
        last_stalled_renewal=fresh.returned;++stalled_renewals;
        if(options.trace)options.trace(45,sequence,blocked,stalled_renewals);
        return true;
    }
    XrTime display_time(const XrFrameState& prediction,std::int64_t* display_qpc=nullptr) {
        auto result=prediction.predictedDisplayTime;
        if(auto at=prediction_qpc(prediction)) {
            const auto deficit=clock_ns()+PrivateOutputSchedule::preparation_lead-*at;
            // Cleanup/late-CPU fallback only. Content delivery renews expired
            // native cycles before posting lookahead; changing this timestamp
            // alone cannot renew a SteamVR cycle after an input gap.
            if(deficit>0) {const auto step=period(prediction.predictedDisplayPeriod);
                result+=(deficit+step-1)/step*step;}
            if(display_qpc)*display_qpc=*at+(result-prediction.predictedDisplayTime);
        }
        return result;
    }
    void run_native_contract() noexcept {
        bool waited=false,begun=false;
        const bool adaptive=options.native_adaptive_wait_lookahead;
        bool prefetched=false;
        XrFrameState prediction{XR_TYPE_FRAME_STATE};
        try {
            auto result=XR_SUCCESS;
            const auto next_clock=[&](std::uint64_t ordinal) {
                // A policy change cannot cancel a Wait that already owns a
                // native cycle. Consume it once, then choose the next policy.
                if(prefetched) {
                    auto value=take_wait();prefetched=false;return value;
                }
                WaitResult value;value.entered=clock_ns();value.result=real_wait(value.prediction);value.returned=clock_ns();
                if(tracing())options.trace(18,ordinal,value.entered,GetCurrentThreadId());
                return std::optional<WaitResult>(value);
            };
            auto seed=next_clock(0);
            if(seed){prediction=seed->prediction;result=seed->result;waited=XR_SUCCEEDED(result);}
            else result=XR_ERROR_SESSION_NOT_RUNNING;
            XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
            if(XR_SUCCEEDED(result))result=options.real.begin(options.real.session,&begin);
            if(XR_SUCCEEDED(result)) {
                waited=false;begun=true;
                XrFrameEndInfo empty{XR_TYPE_FRAME_END_INFO};empty.environmentBlendMode=XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
                empty.displayTime=prediction.predictedDisplayTime;
                result=options.real.end(options.real.session,&empty);begun=false;
            }
            if(XR_FAILED(result) && !stopping)fail(result);
            while(!stopping) {
                {std::unique_lock lock(mutex);changed.wait(lock,[&]{return stopping || pending;});if(stopping)break;}
                // Normal delivery takes Wait on this consumer. Full refresh owns
                // exactly one future Wait after Begin, even while the producer
                // is idle. Image readiness gates Begin/End, not this prediction.
                // Renew expired cycles below without discarding the FIFO head.
                auto clock=next_clock(++content_wait_jobs);
                if(!clock)break;
                result=clock->result;prediction=clock->prediction;
                waited=XR_SUCCEEDED(result);
                if(XR_FAILED(result)){fail(result);break;}
                std::shared_ptr<Packet> packet;
                {std::unique_lock lock(mutex);changed.wait(lock,[&]{return stopping || !prepared.empty();});
                 if(stopping)break;packet=std::move(prepared.front());prepared.pop_front();}
                const auto release_at=clock_ns();
                result=release_prepared(*packet);
                const auto release_done=clock_ns();
                if(tracing())options.trace(35,packet->sequence,release_at,release_done);
                auto begin_at=clock_ns();
                if(XR_SUCCEEDED(result))result=options.real.begin(options.real.session,&begin);
                auto begin_done=clock_ns();
                if(XR_SUCCEEDED(result)){waited=false;begun=true;}
                const auto renewal_started=clock_ns();
                unsigned renewed{};
                // Sparse-input regression from V592: a native Wait completed
                // before slow source work can be stale by Begin. Preserve the
                // same FIFO packet and renew only that unsubmitted XR cycle.
                // Do not renew a CURRENT prediction to satisfy an invented
                // CPU deadline or reserve another physical display slot.
                while(!stopping && XR_SUCCEEDED(result) && prediction.shouldRender && !renewals_stalled() &&
                      !renewal_budget_exhausted(renewed,renewal_started,packet->sequence,prediction)) {
                    const auto target=prediction_qpc(prediction);
                    if(!target || *target>clock_ns())break;
                    if(tracing())options.trace(23,packet->sequence,*target,clock_ns());
                    if(renewed && renewed%8==0 && !sleep_until(clock_ns()+period(prediction.predictedDisplayPeriod),1'250'000))break;
                    auto fresh=next_clock(0);
                    if(!fresh){result=XR_ERROR_SESSION_NOT_RUNNING;break;}
                    result=fresh->result;
                    if(XR_FAILED(result))break;
                    prediction=fresh->prediction;clock=std::move(fresh);
                    waited=true;begin_at=clock_ns();result=options.real.begin(options.real.session,&begin);begin_done=clock_ns();
                    if(XR_SUCCEEDED(result)){waited=false;begun=true;++renewed;}
                    if(XR_SUCCEEDED(result) && renewal_stalled(*clock,period(prediction.predictedDisplayPeriod),packet->sequence,begin_done))break;
                }
                if(XR_FAILED(result) || stopping) {
                    if(XR_FAILED(result) && !stopping)fail(result);
                    retire(packet);fifo->retire();break;
                }
                if(tracing()) {
                    options.trace(33,packet->sequence,begin_at,begin_done);
                    options.trace(7,packet->sequence,clock->entered,0);options.trace(6,packet->sequence,clock->returned,0);
                    options.trace(15,packet->sequence,release_at,release_done-release_at);
                    options.trace(24,packet->sequence,prediction_qpc(prediction).value_or(0),renewed);
                }
                auto end=packet->info;end.displayTime=prediction.predictedDisplayTime;
                if(!prediction.shouldRender){end.layerCount=0;end.layers=nullptr;}
                if(options.trace)options.trace(3,packet->sequence,end.displayTime,prediction.predictedDisplayTime);
                bool prefetch_next=false;
                if(adaptive) {
                    std::scoped_lock lock(mutex);
                    prefetch_next=stabilization_active && prediction.shouldRender && refresh_wait_policy.enabled(clock_ns());
                }
                if(prefetch_next) {
                    // Begin has completed, hence a future native Wait is legal.
                    // It must not issue any Begin/End or consume another image.
                    if(!post_wait(0,false)) {
                        if(!stopping)fail(XR_ERROR_CALL_ORDER_INVALID);
                        retire(packet);fifo->retire();break;
                    }
                    prefetched=true;
                }
                if(adaptive && tracing())options.trace(38,packet->sequence,prefetch_next?1:0,prefetched?1:0);
                const auto entered=clock_ns();if(packet->batch_credit)if(auto observer=output_started.load())(*observer)(entered);
                    result=options.real.end(options.real.session,&end);const auto returned=clock_ns();begun=false;
                observe_capture(*packet,end,result,entered,returned);
                if(packet->delivery)packet->delivery->completed(result==XR_SUCCESS && end.layerCount,
                    entered,returned,prediction_qpc(prediction).value_or(0),packet->prepared_at);
                if(options.accepted_output && result==XR_SUCCESS && end.layerCount)options.accepted_output(returned);
                    if(!options.independent_pacing && std::exchange(packet->batch_credit,false))notify_output_retired(entered,
                    packet->copy_ns+release_done-release_at,packet->first_output_target,packet->spare_ns);
                if(options.trace)options.trace(8,packet->sequence,entered,0);
                if(XR_SUCCEEDED(result))trace(2,packet->sequence);
                result=drop_refused_frame(packet->sequence,result);
                if(XR_FAILED(result))fail(result);
                retire(packet);fifo->retire();
                if(XR_FAILED(result))break;
            }
        } catch(...) {fail(XR_ERROR_RUNTIME_FAILURE);}
        if(waited){XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};begun=XR_SUCCEEDED(options.real.begin(options.real.session,&begin));}
        if(begun){XrFrameEndInfo empty{XR_TYPE_FRAME_END_INFO};empty.environmentBlendMode=XR_ENVIRONMENT_BLEND_MODE_OPAQUE;empty.displayTime=display_time(prediction);options.real.end(options.real.session,&empty);}
        stopping=true;changed.notify_all();
        if(adaptive) {
            if(waiter.joinable())waiter.join();
            std::optional<WaitResult> remaining;
            {std::scoped_lock lock(mutex);remaining=std::move(wait_result);wait_result.reset();wait_job.reset();}
            if(remaining && XR_SUCCEEDED(remaining->result)) {
                XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
                if(XR_SUCCEEDED(options.real.begin(options.real.session,&begin))) {
                    XrFrameEndInfo empty{XR_TYPE_FRAME_END_INFO};empty.environmentBlendMode=XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
                    empty.displayTime=display_time(remaining->prediction);options.real.end(options.real.session,&empty);
                }
            }
        }
    }
    // Common final consumer for the isolated route. No Framework/Director,
    // learned RIFE gate or generator-specific timing enters it. Its automatic
    // allowance changes expiry/admission margin, never the native refresh grid.
    // The preceding native End has returned. Release ONLY the prepared FIFO
    // head now (zero sleep), so the preparer may acquire/wait/copy the
    // following image while serial xrWaitFrame blocks. Keep it in the FIFO:
    // no later packet may replace the last-released native image before its own turn.
    bool release_independent_head_now() {
        if(options.hold_shared_sink_until_end)return true;
        std::shared_ptr<Packet> head;
        {std::scoped_lock lock(mutex);
         if(!prepared.empty())head=prepared.front();}
        if(head && !expired_independent(*head)) {
            const bool new_release=tracing() && std::any_of(head->targets.begin(),head->targets.end(),
                [](const auto& target){return !target->released;});
            const auto result=release_prepared(*head);
            if(XR_FAILED(result)){if(!stopping)fail(result,"independent_release_head");return false;}
            if(new_release)options.trace(73,head->sequence,clock_ns(),clock_ns());
        }
        return true;
    }
    WaitResult run_serial_independent_wait(std::uint64_t& ordinal) noexcept {
        WaitResult result;
        result.entered=clock_ns();
        try {result.result=real_wait(result.prediction);}
        catch(...) {result.result=XR_ERROR_RUNTIME_FAILURE;}
        result.returned=clock_ns();
        if(options.trace)try {
            options.trace(86,++ordinal,result.entered,result.returned);
        }catch(...) {}
        return result;
    }
    void run_independent() noexcept {
        bool begun=false;
        last_end_display.store(0);
        last_end_prediction=0;
        last_native_cycle_prediction=0;
        independent_wait_slew_ns.store(0,std::memory_order_relaxed);
        XrFrameState prediction{XR_TYPE_FRAME_STATE};
        IndependentDeliveryReserve reserve;
        IndependentDeliveryClock cadence;
        const auto observe_lateness=[&](std::int64_t available,std::int64_t due,std::int64_t physical,const IndependentRecoveryTiming& timing,bool binding=false) {
            if(interrupted_slot(due,binding))return;
            // An optional surface's known CPU setup/retirement pause is not
            // recurring synthesis lateness. Keep stale-image expiry intact;
            // do not purchase persistent tolerance for deadlines it crossed.
            const auto first_due=due-std::clamp(timing.scheduled_offset,std::int64_t{},physical*5);
            if(!optional_work_active.load() && first_due>std::max(optional_work_finished.load(),generation_initialized_at.load())) {
                const bool sampled=reserve.observe_source(available,due,physical,timing,binding);
                if(timing.accelerated && tracing())options.trace(105,first_due,sampled?0:timing.source_queued?1:2,available);
            }
            else if(tracing() && available>due+reserve.reserve()+physical/2)
                options.trace(101,0,due,available);
        };
        struct FinishCycle {
            IndependentDeliveryClock& clock;
            std::int64_t handed{};
            bool advance{true};
            bool pair_head{};
            bool protect_next{};
            bool reanchor_serial{};
            ~FinishCycle(){
                if(!advance)return;
                if(reanchor_serial && handed)clock.reanchor(handed,protect_next);
                else clock.finish(handed,pair_head,protect_next);
            }
        };
        std::int64_t last_wait_cost{},last_period{11'111'111};
        std::int64_t last_binding_handoff{};
        struct DeliverySample {std::shared_ptr<Packet> packet;std::int64_t entered{};};
        std::deque<DeliverySample> pending_samples;
        bool accelerated_residence{};
        const auto record_residence=[&](const Packet& packet,std::int64_t entered,std::int64_t ready,std::int64_t physical) {
            if(accelerated_residence!=packet.recovery.accelerated) {
                independent_ready_residence=0;accelerated_residence=packet.recovery.accelerated;
            }
            const auto age=independent_queue_residence(entered,ready,physical,packet.recovery.scheduled_offset);
            const auto prior=independent_ready_residence.load();
            independent_ready_residence=prior?prior+(age-prior)/16:age;
            if(packet.recovery.accelerated && tracing())
                options.trace(96,packet.sequence,std::max(std::int64_t{},entered-ready),packet.recovery.scheduled_offset);
            if(packet.phase_head || (packet.recovery.accelerated && !packet.recovery.scheduled_offset)) {
                std::scoped_lock lock(mutex);
                if(entered>independent_pair_head.entered) {
                    const auto copy_ready=std::max(ready,packet.prepared_at);
                    const auto synth_ready=packet.independent_available_at>0
                        ? packet.independent_available_at : copy_ready;
                    independent_pair_head={entered,copy_ready,
                        independent_phase_source_due(packet.independent_due,packet.recovery),
                        d11_binding_handoff(packet)?packet.binding_wait:-1,packet.prepared_at,
                        synth_ready};
                }
            }
        };
        std::shared_ptr<Packet> held;
        std::vector<std::uint64_t> held_serials;
        const auto remember=[&](const std::shared_ptr<Packet>& packet) {
            std::scoped_lock lock(mutex);
            held=packet;held_serials.clear();
            for(const auto& lease:packet->leases)held_serials.push_back(destination(*lease.chain).release_serial);
        };
        const auto held_reusable_locked=[&] {
            // Replaying OSR with a new display time would relabel an image
            // reconstructed for an older head pose. Let the compositor retain
            // its last scene until a fresh, correctly timestamped image arrives.
            if(stopping || !prepared.empty() || !held || held->content_time || held->leases.size()!=held_serials.size())return false;
            for(std::size_t i=0;i<held->leases.size();++i) {
                const auto& chain=held->leases[i].chain;
                const auto found=chains.find(chain->handle);
                const auto& endpoint=destination(*chain);
                if(chain->destroying || found==chains.end() || found->second!=chain ||
                    endpoint.pending_target || endpoint.release_serial!=held_serials[i])return false;
            }
            return true;
        };
        const auto pin_held_locked=[&] {
            if(!held_reusable_locked())return false;
            for(const auto& lease:held->leases){++lease.chain->consumers;++destination(*lease.chain).replay_users;}
            return true;
        };
        const auto pin_held=[&] {
            std::scoped_lock lock(mutex);
            return pin_held_locked();
        };
        const auto unpin_held=[&] {
            {std::scoped_lock lock(mutex);
             for(const auto& lease:held->leases){--lease.chain->consumers;--destination(*lease.chain).replay_users;}}
            changed.notify_all();
        };
        std::optional<WaitResult> pending_seed_wait;
        bool have_waited_cycle=false;
        try {
            // Execute xrWaitFrame -> xrBeginFrame -> xrEndFrame strictly serially
            // on this single consumer thread. Wait for application frame demand
            // before touching the native runtime (OpenComposite startup contract).
            std::uint64_t independent_wait_ordinal{};
            {
                std::unique_lock lock(mutex);
                changed.wait(lock,[&]{return stopping || independent_frame_requested;});
            }
            if(!stopping) {
                pending_seed_wait=run_serial_independent_wait(independent_wait_ordinal);
            }
            // OpenComposite (e.g. Skyrim VR) can Wait/Begin once on a throwaway
            // startup session without ever submitting xrEndFrame before
            // xrDestroySession. Keep the seed Wait for predict_frame(), but do
            // not spin native Begin/End cycles until the app submits a frame.
            {
                std::unique_lock lock(mutex);
                changed.wait(lock,[&]{return stopping || accepted_packets>0 || !prepared.empty() ||
                    (pending_seed_wait && XR_FAILED(pending_seed_wait->result));});
            }
            unsigned expired_cycles{};
            std::int64_t expired_started{};
            bool seen_physical_clock=false;
            bool streaming_physical_clock=false;
            std::int64_t last_clean_delivery_ns{};
            std::int64_t vdxr_grid_anchor{};
            std::int64_t vdxr_end_block_ns{};
            std::int64_t pimax_wake_anchor{};
            std::int64_t serial_cycle_anchor{};
            std::int64_t prev_wait_leave_ns{};
            unsigned consecutive_nonblocking_waits{};
            unsigned consecutive_idle_replays{};
            bool prev_cycle_slept_grid{};
            std::int64_t last_end_duration_ns{};
            unsigned consecutive_end_blocked_fast_waits{};
            bool steamvr_end_paced_grid{};
            RuntimeHalfRateDetector half_rate;
            const auto observe_vdxr_end_block=[&](std::int64_t end_dur,std::int64_t grace_waited) {
                if(!options.virtual_desktop_runtime)return;
                // When xrEndFrame still blocked (>= 1 ms) after a grace wait,
                // the total remaining window from ready_wait_start to
                // PoseUpdatedEvent includes both the grace wait and the block.
                // When xrEndFrame returned immediately (< 1 ms), drop quickly
                // so replay_grace never overshoots PoseUpdatedEvent.
                const auto sample=std::clamp<std::int64_t>(
                    end_dur>=1'000'000 ? end_dur+grace_waited : end_dur,0,last_period);
                if(!vdxr_end_block_ns)vdxr_end_block_ns=sample;
                else vdxr_end_block_ns+=sample<vdxr_end_block_ns
                    ? (sample-vdxr_end_block_ns)/2
                    : (sample-vdxr_end_block_ns)/8;
            };
            while(!stopping) {
                bool clean_demand_cycle=false;
                bool waited_for_clean_demand=false;
                if(!pending_seed_wait &&
                   clean_bypass.load(std::memory_order_acquire) && clean_subcap_active(clock_ns())) {
                    clean_demand_cycle=true;
                    std::unique_lock lock(mutex);
                    if(prepared.empty()) {
                        // In sub-cap all-off passthrough, wait for the next
                        // real game frame instead of spinning full-rate replays.
                        // Keep a ~5 Hz (200 ms) keep-alive heartbeat so runtimes
                        // stay connected during pauses or headset home switches.
                        waited_for_clean_demand=true;
                        changed.wait_for(lock,std::chrono::milliseconds(200),[&]{
                            return stopping || !clean_bypass.load(std::memory_order_acquire) || !prepared.empty();
                        });
                        if(stopping)break;
                        const auto woke=clock_ns();
                        last_end_duration_ns=0;
                        if(prepared.empty() || (last_clean_delivery_ns && woke-last_clean_delivery_ns>last_period))
                            note_independent_clean_starved_locked(woke);
                    }
                }
                // Release the prepared FIFO head before blocking in serial
                // xrWaitFrame so the preparer can acquire/copy the next frame
                // concurrently (skipped when hold_shared_sink_until_end is set).
                if(!release_independent_head_now())break;
                bool has_physical_clock=false;
                std::int64_t phys_anchor_at{};
                std::int64_t phys_anchor_period{};
                if(options.physical_clock)if(const auto phys=options.physical_clock()) {
                    has_physical_clock=true;
                    seen_physical_clock=true;
                    phys_anchor_at=phys->at;
                    phys_anchor_period=phys->period;
                    if(phys->streaming_vsync && !streaming_physical_clock) {
                        streaming_physical_clock=true;
                        if(tracing())options.trace(107,2,phys->at,phys->period?phys->period:last_period);
                    }
                }
                const bool steamvr_physical_session=has_physical_clock || seen_physical_clock || options.steamvr_runtime;
                // Execute xrWaitFrame(N) serially on the consumer thread after
                // xrEndFrame(N-1) completed. No cross-thread overlap, no
                // open-loop sync_physical_clock / sync_wait_boundary chasing.
                WaitResult clock;
                if(pending_seed_wait) {
                    clock=std::move(*pending_seed_wait);
                    pending_seed_wait.reset();
                } else {
                    clock=run_serial_independent_wait(independent_wait_ordinal);
                }
                if(stopping) {
                    if(XR_SUCCEEDED(clock.result))pending_seed_wait=std::move(clock);
                    break;
                }
                const auto prev_wait_prediction=last_native_cycle_prediction.load();
                prediction=clock.prediction;
                struct RecordCyclePrediction {
                    std::atomic<XrTime>& slot;
                    XrTime value{};
                    bool done{};
                    ~RecordCyclePrediction(){if(!done && value>0)slot.store(value);}
                } record_cycle{last_native_cycle_prediction,prediction.predictedDisplayTime};
                const auto wait_enter=clock.entered,wait_leave=clock.returned;
                auto result=clock.result;
                if(XR_FAILED(result)){if(!stopping)fail(result,"independent_wait");break;}
                have_waited_cycle=true;
                const auto raw_period=prediction.predictedDisplayPeriod>=2'000'000 && prediction.predictedDisplayPeriod<=50'000'000
                    ? prediction.predictedDisplayPeriod : period(prediction.predictedDisplayPeriod);
                const auto wait_cost=wait_leave-wait_enter;
                const auto prior_wait_cost=last_wait_cost;
                last_wait_cost=wait_cost;
                const auto base_for_distinct=half_rate.base_period()?half_rate.base_period():raw_period;
                const bool distinct_prediction=!last_end_prediction ||
                    prediction.predictedDisplayTime>=last_end_prediction+base_for_distinct/2;
                const bool clamped_duplicate=last_end_prediction>0 &&
                    prediction.predictedDisplayTime<=last_end_prediction+1'000;
                const auto hr=half_rate.observe(raw_period,prediction.predictedDisplayTime,distinct_prediction && !clamped_duplicate);
                if(hr.transitioned) {
                    independent_runtime_half_rate.store(hr.active,std::memory_order_relaxed);
                    if(options.trace)options.trace(113,hr.active?1:0,raw_period,hr.display_delta);
                }
                const auto physical=hr.active?hr.effective_period:period(prediction.predictedDisplayPeriod);
                if(options.independent_pacing)independent_period.store(physical,std::memory_order_relaxed);
                last_period=physical;
                if(options.virtual_desktop_runtime && wait_cost>=1'000'000)vdxr_grid_anchor=wait_leave;
                // Only count a <1 ms xrWaitFrame return as evidence of a
                // non-blocking runtime when the preceding cycle did NOT already
                // spend >= 3/4 P between prev_wait_leave and wait_enter (e.g. a
                // hitch, long End, or previous grid sleep). Requiring >= 2 such
                // fast waits prevents a single slow frame on SteamVR/Pimax from
                // self-latching into open-loop cadence sleeps for the rest of
                // the session.
                const std::int64_t inter_wait_ns=(prev_wait_leave_ns>0 && wait_enter>prev_wait_leave_ns)
                    ? (wait_enter-prev_wait_leave_ns) : 0;
                if(wait_cost>=1'000'000) {
                    consecutive_nonblocking_waits=0;
                    consecutive_end_blocked_fast_waits=0;
                    steamvr_end_paced_grid=false;
                } else if(waited_for_clean_demand) {
                    // Keep steamvr_end_paced_grid latched across transient
                    // demand waits: EndFrame blocking is a runtime property.
                    consecutive_end_blocked_fast_waits=0;
                } else {
                    if(!clean_demand_cycle && !prev_cycle_slept_grid &&
                       (prev_wait_leave_ns==0 || inter_wait_ns<physical*3/4)) {
                        ++consecutive_nonblocking_waits;
                    }
                    if(steamvr_physical_session && !steamvr_end_paced_grid && !prev_cycle_slept_grid) {
                        if(last_end_duration_ns>=physical/3) {
                            if(++consecutive_end_blocked_fast_waits>=3) {
                                steamvr_end_paced_grid=true;
                            }
                        } else {
                            consecutive_end_blocked_fast_waits=0;
                        }
                    }
                }
                prev_wait_leave_ns=wait_leave;
                const auto cycle_start=clock_ns();
                const bool steamvr_end_grid_active=steamvr_end_paced_grid && !waited_for_clean_demand;
                if(steamvr_end_grid_active && has_physical_clock && phys_anchor_at>0) {
                    const auto step=cadence.sync_physical_clock(
                        phys_anchor_at,phys_anchor_period?phys_anchor_period:physical);
                    if(step && tracing())options.trace(107,0,step,cadence.target());
                }
                cadence.claim(cycle_start,physical,distinct_prediction);
                FinishCycle cycle{cadence};
                const auto predicted_qpc=prediction_qpc(prediction);
                const auto window_start=cycle_start;
                auto window=independent_window_end(window_start,predicted_qpc.value_or(0),physical);
                // Serial xrWaitFrame is the primary pacemaker. Keep
                // IndependentDeliveryClock's grid only as a safety fallback
                // when xrWaitFrame repeatedly returns non-blocking (< 1 ms)
                // without prior inter-wait work explaining the short wait, or
                // when SteamVR/Steam Frame shifts blocking into xrEndFrame.
                const bool nonblocking_wait=!streaming_physical_clock && !clean_demand_cycle &&
                    cadence.delivered() && wait_cost<1'000'000 && consecutive_nonblocking_waits>=2;
                if(!serial_cycle_anchor || std::abs(cycle_start-(serial_cycle_anchor+physical))>physical/2) {
                    serial_cycle_anchor=cycle_start;
                } else {
                    serial_cycle_anchor+=physical;
                    serial_cycle_anchor+=(cycle_start-serial_cycle_anchor)/16;
                }
                const bool use_grid=nonblocking_wait || steamvr_end_grid_active;
                independent_cycle_at=use_grid?cadence.target():serial_cycle_anchor;
                auto cutoff=window-1'250'000;
                auto entry_deadline=window-250'000;
                const bool guided_late=options.late_guided_readiness && options.late_guided_readiness();
                cycle.reanchor_serial=!use_grid;
                const auto entry_checked=clock_ns();
                const auto spaced=cadence.entry(entry_checked,use_grid);
                auto granted=cadence.entry_in_window(entry_checked,use_grid,cutoff);
                // VDXR fast-wait spin-suppression hold: advance the VDXR anchor
                // by whole physical periods (+P) rather than resetting to the
                // held submit timestamp, preventing cumulative -spin_lead drift.
                bool vdxr_held=false;
                std::int64_t vdxr_next_tick{};
                if(options.virtual_desktop_runtime && !clean_demand_cycle &&
                   wait_cost<1'000'000 && vdxr_grid_anchor>0) {
                    const auto spin_lead=std::min<std::int64_t>(3'500'000,physical/3);
                    auto next_tick=vdxr_grid_anchor+physical;
                    if(next_tick<entry_checked-physical/2) {
                        next_tick+=((entry_checked-next_tick+physical/2)/physical)*physical;
                    }
                    vdxr_next_tick=next_tick;
                    auto vdxr_hold=next_tick-spin_lead;
                    const bool can_extend_window=predicted_qpc && *predicted_qpc>vdxr_hold+1'250'000 &&
                        distinct_prediction && vdxr_hold<=window_start+2*physical;
                    if(!can_extend_window && vdxr_hold>=cutoff)vdxr_hold=cutoff-250'000;
                    if(vdxr_hold>entry_checked && vdxr_hold<=window_start+physical+1'000'000) {
                        granted=std::max(granted,vdxr_hold);
                        vdxr_held=true;
                    }
                }
                // Pimax wake-jitter-absorbing pre-Begin cushion: pi_server's
                // Adaptive Frame Start uses mean(doneTime - waitReturnTime) + 2ms
                // on a standard CreateWaitableTimerW. Holding ~2ms before
                // xrBeginFrame on early/normal wakes (shrinking to 0ms on late
                // wakes) absorbs CreateWaitableTimerW/RPC wake jitter while
                // keeping doneTime - beginTime tiny (Smart Smoothing safe).
                bool pimax_held=false;
                std::int64_t pimax_cushion{};
                if(options.pimax_runtime && !clean_demand_cycle && wait_cost>=1'000'000) {
                    if(!pimax_wake_anchor || std::abs(wait_leave-(pimax_wake_anchor+physical))>physical/2) {
                        pimax_wake_anchor=wait_leave;
                    } else {
                        pimax_wake_anchor+=physical;
                        pimax_wake_anchor+=(wait_leave-pimax_wake_anchor)/16;
                    }
                    pimax_cushion=std::min<std::int64_t>(2'000'000,physical/5);
                    const auto pimax_hold=std::min(pimax_wake_anchor+pimax_cushion,
                        entry_checked+pimax_cushion+500'000);
                    if(pimax_hold>entry_checked && pimax_hold<cutoff) {
                        granted=std::max(granted,pimax_hold);
                        pimax_held=true;
                    }
                }
                prev_cycle_slept_grid=(use_grid || vdxr_held) && granted>entry_checked+1'000'000;
                if(granted>=cutoff && predicted_qpc && *predicted_qpc>granted+1'250'000 &&
                   (steamvr_physical_session || (distinct_prediction && granted<=window_start+2*physical))) {
                    window=independent_window_end(std::max(window_start,granted),*predicted_qpc,physical);
                    cutoff=window-1'250'000;
                    entry_deadline=window-250'000;
                    if(vdxr_held)granted=std::min(granted,cutoff-250'000);
                    else granted=cadence.entry_in_window(entry_checked,use_grid,cutoff);
                }
                const bool expired_prediction=predicted_qpc && *predicted_qpc<=entry_checked+1'250'000;
                if((clamped_duplicate && !expired_prediction) || granted>=cutoff || expired_prediction) {
                    if(tracing())options.trace(98,0,granted,cutoff);
                    cycle.advance=false;
                    if(!distinct_prediction || clamped_duplicate)last_wait_cost=prior_wait_cost;
                    if(!expired_cycles)expired_started=entry_checked;
                    ++expired_cycles;
                    XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
                    result=options.real.begin(options.real.session,&begin);
                    if(XR_FAILED(result)){if(!stopping)fail(result,clamped_duplicate?"independent_begin_dup":"independent_begin_expired");break;}
                    have_waited_cycle=false;begun=true;
                    if(!expired_prediction && prediction.shouldRender && pin_held()) {
                        auto end=held->info;
                        auto recovery_time=display_time(prediction);
                        const auto prev_end=last_end_display.load();
                        if(prev_end>0 && recovery_time<=prev_end)recovery_time=prev_end+1;
                        end.displayTime=recovery_time;
                        const auto entered=clock_ns();
                        const auto end_result=options.real.end(options.real.session,&end);
                        const auto end_done=clock_ns();
                        begun=false;
                        unpin_held();
                        if(XR_SUCCEEDED(end_result)) {
                            last_end_duration_ns=std::max<std::int64_t>(0,end_done-entered);
                            if(recovery_time>prev_end)last_end_display=recovery_time;
                            if(prediction.predictedDisplayTime>last_end_prediction.load())
                                last_end_prediction=prediction.predictedDisplayTime;
                            if(options.trace)options.trace(70,held->sequence,entered,end_done);
                        } else {
                            last_end_duration_ns=0;
                            held.reset();
                            if(end_result==XR_ERROR_SESSION_LOST || end_result==XR_ERROR_INSTANCE_LOST ||
                               end_result==XR_ERROR_SESSION_NOT_RUNNING) {
                                if(!stopping)fail(end_result);
                                break;
                            }
                        }
                    } else if(!steamvr_physical_session && clamped_duplicate && !expired_prediction && expired_cycles==1) {
                        // A newer frame already replaced the native swapchain image so held
                        // cannot be pinned. Do not flash a 0-layer black frame on a single
                        // duplicate +1ns prediction; let the next Wait/Begin discard this
                        // duplicate slot and deliver the waiting fresh frame on a distinct slot.
                    } else {
                        XrFrameEndInfo empty{XR_TYPE_FRAME_END_INFO};
                        empty.environmentBlendMode=XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
                        auto recovery_time=display_time(prediction);
                        const auto prev_end=last_end_display.load();
                        if(prev_end>0 && recovery_time<=prev_end)recovery_time=prev_end+1;
                        empty.displayTime=recovery_time;
                        const auto end_result=options.real.end(options.real.session,&empty);
                        begun=false;
                        last_end_duration_ns=0;
                        if(XR_SUCCEEDED(end_result)) {
                            if(recovery_time>prev_end)last_end_display=recovery_time;
                            if(prediction.predictedDisplayTime>last_end_prediction.load())
                                last_end_prediction=prediction.predictedDisplayTime;
                        } else if(end_result==XR_ERROR_SESSION_LOST || end_result==XR_ERROR_INSTANCE_LOST ||
                                  end_result==XR_ERROR_SESSION_NOT_RUNNING) {
                            if(!stopping)fail(end_result);
                            break;
                        }
                        if(tracing())options.trace(56,0,entry_checked-expired_started,expired_cycles);
                    }
                    if(expired_cycles>1 && wait_cost<1'000'000 && !sleep_until(clock_ns()+physical,1'250'000))break;
                    continue;
                }
                expired_cycles=0;expired_started=0;
                const auto replay_cutoff=steamvr_physical_session && cadence.delivered() && !guided_late
                    ? independent_physical_replay_cutoff(granted,
                        use_grid?cadence.target():wait_leave,physical,cadence.lead(),cutoff)
                    : cutoff;
                const auto readiness_deadline=guided_late
                    ? independent_readiness_deadline(window,true)
                    : replay_cutoff;
                if(granted>clock_ns() && !sleep_until(granted,500'000))break;
                const auto cap=options.independent_buffer?std::min(kIndependentMaximumReserveFrames,options.independent_buffer()):kIndependentMaximumReserveFrames;
                if(options.release_on_d11_binding_submit && independent_interrupted_before.load())
                    independent_reserve_limit=physical*cap;
                reserve.set_limit(physical*cap);independent_reserve=reserve.reserve();
                if(last_binding_handoff>independent_interrupted_before.load() &&
                   wait_leave-last_binding_handoff>2*physical) {
                    const auto stalled=std::find_if(pending_samples.begin(),pending_samples.end(),[&](const auto& sample) {
                        return d11_binding_handoff(*sample.packet) &&
                            independent_copy_interrupted(last_binding_handoff,wait_leave,
                                sample.packet->prepared_at,sample.packet->copy_completed_at.load(),physical);
                    });
                    if(stalled!=pending_samples.end()) {
                        independent_reserve_limit=physical*cap;
                        independent_interrupted_before=wait_leave;
                        reserve.interrupted();
                        if(tracing())options.trace(110,stalled->packet->sequence,last_binding_handoff,wait_leave);
                    }
                }
                std::deque<IndependentMiss> misses;
                {std::scoped_lock lock(mutex);misses.swap(independent_misses);}
                for(const auto& [due,at,timing,binding]:misses)observe_lateness(at,due,physical,timing,binding);
                // Retire measurements in presentation order. The presenter
                // never waits here. Only measured GPU completion can train
                // the buffer or shorten its allowance on a queued handoff.
                while(!pending_samples.empty()) {
                    const auto& [sample,entered]=pending_samples.front();
                    const auto ready=sample->copy_completed_at.load();
                    if(!ready)break;
                    const auto available=sample->source_ready_at.load(std::memory_order_acquire);
                    const bool binding=d11_binding_handoff(*sample);
                    if(sample->independent_due && !interrupted_slot(sample->independent_due,binding)) {
                        observe_lateness(available,sample->independent_due,physical,sample->recovery,binding);
                        if(entered && independent_ready_residence.load()<=physical/2+2'000'000)
                            reserve.delivered(available,sample->independent_due+reserve.reserve(),entered,physical,sample->recovery.accelerated);
                    }
                    if(entered)record_residence(*sample,entered,ready,physical);
                    if(tracing())options.trace(63,sample->sequence,available,sample->independent_due);
                    pending_samples.pop_front();
                }
                independent_reserve=reserve.reserve();
                std::shared_ptr<Packet> preparing;
                {std::scoped_lock lock(mutex);preparing=independent_preparing.lock();}
                if(preparing && preparing->independent_due && superseded_independent_batch(*preparing)) {
                    const auto at=clock_ns();
                    if(independent_expired(preparing->independent_due,at,
                        independent_allowance(*preparing,reserve.reserve()),physical)) {
                        preparing->expired_by_director=true;
                        changed.notify_all();
                    }
                }
                std::shared_ptr<Packet> packet;
                const auto ready_wait_start=clock_ns();
                std::int64_t ready_wait_ns{};
                std::int64_t active_replay_grace{};
                auto wait_deadline=readiness_deadline;
                auto active_window=window;
                auto active_entry_deadline=entry_deadline;
                bool idle_recorded=false;
                bool pinned_replay=false;
                bool superseded_clean=false;
                bool superseded_this_cycle=false;
                bool clean_cap_proven=false;
                // Allow a short bounded grace wait when prepared is empty so
                // sub-ms late fresh frames are not lost to an immediate replay,
                // while staying inside Pimax's pre-Begin cushion budget. Applies
                // to guided DLSS-G/FSR3/Hybrid sessions too so blocking wakes
                // never sleep ~10.8ms waiting out the refresh on an empty queue.
                if(prediction.shouldRender) {
                    auto replay_grace=std::min<std::int64_t>(1'500'000,physical/6);
                    if(options.virtual_desktop_runtime) {
                        if(consecutive_idle_replays==0) {
                            // On VDXR, once PoseUpdatedEvent fires asyncSubmissionThread
                            // sits idle for the rest of the refresh. Let a transient late
                            // frame land inside the same refresh instead of replaying
                            // 1-7 ms before synthesis completes; once idle replays once,
                            // drop back to fast heartbeat cadence.
                            replay_grace=std::max(replay_grace,physical*3/5);
                        }
                        if(vdxr_end_block_ns>2'500'000) {
                            // On VDXR, xrWaitFrame's P-2ms running-start escape can
                            // wake well before asyncSubmissionThread finishes
                            // PoseUpdatedEvent, leaving xrEndFrame blocked for
                            // 3-12 ms. Waiting up to (vdxr_end_block_ns - 2 ms),
                            // bounded by remaining refresh budget, lets late fresh
                            // frames land before VDXR could even consume a replay.
                            const auto vdxr_margin=std::min<std::int64_t>(2'000'000,physical/5);
                            const auto remaining_budget=std::max<std::int64_t>(0,physical-wait_cost-vdxr_margin);
                            const auto vdxr_grace=std::min({vdxr_end_block_ns-vdxr_margin,remaining_budget,physical*3/4});
                            if(vdxr_grace>replay_grace)replay_grace=vdxr_grace;
                        }
                    } else if(options.pimax_runtime) {
                        // On Pimax, xrBeginFrame is called after this wait so Smart
                        // Smoothing (doneTime - beginTime) stays minimal. Avoid clamping
                        // late wakes to pimax_wake_anchor + pimax_cushion (which yielded
                        // 0 ms grace after sleep_until(granted) or on late wakes); allow
                        // up to P/2 total wait from wake during active rendering and
                        // fall back to fast heartbeat on sustained idle.
                        const auto pimax_slept=pimax_held
                            ? std::max<std::int64_t>(0,ready_wait_start-entry_checked)
                            : std::int64_t{};
                        const auto pimax_budget=consecutive_idle_replays==0
                            ? std::max(replay_grace,physical/2)
                            : replay_grace;
                        replay_grace=std::max<std::int64_t>(0,pimax_budget-pimax_slept);
                    }
                    const auto grace_deadline=std::min(wait_deadline,ready_wait_start+replay_grace);
                    if(grace_deadline>ready_wait_start) {
                        active_replay_grace=grace_deadline-ready_wait_start;
                        wait_deadline=grace_deadline;
                    } else {
                        std::scoped_lock lock(mutex);
                        if(prepared.empty() && pin_held_locked())pinned_replay=true;
                    }
                }
                while(!stopping && !pinned_replay) {
                    bool waited_this_pass{};
                    for(;;) {
                        {std::scoped_lock lock(mutex);
                         if(stopping || !prepared.empty())break;
                         if(clock_ns()>=wait_deadline) {
                             if(wait_deadline<cutoff && !held_reusable_locked()) {
                                 wait_deadline=cutoff;
                                 if(clock_ns()>=wait_deadline)break;
                             } else break;
                         }
                         ResetEvent(independent_ready);}
                        const auto left=wait_deadline-clock_ns();if(left<=0)break;
                        waited_this_pass=true;
                        const auto fine_window=wait_deadline>cutoff && wait_deadline==readiness_deadline?1'000'000:0;
                        if(left<=fine_window) {
                            while(!stopping && clock_ns()<wait_deadline &&
                                  WaitForSingleObject(independent_ready,0)!=WAIT_OBJECT_0)YieldProcessor();
                            continue;
                        }
                        LARGE_INTEGER due{};due.QuadPart=-std::max<std::int64_t>(1,(left-fine_window+99)/100);
                        if(!SetWaitableTimer(timer,&due,0,nullptr,nullptr,FALSE)) {fail(XR_ERROR_RUNTIME_FAILURE);break;}
                        HANDLE wake[]={independent_ready,timer};
                        if(WaitForMultipleObjects(2,wake,FALSE,INFINITE)==WAIT_FAILED) {fail(XR_ERROR_RUNTIME_FAILURE);break;}
                    }
                    if(waited_this_pass)ready_wait_ns=std::max(ready_wait_ns,clock_ns()-ready_wait_start);
                    {std::scoped_lock lock(mutex);
                     if(stopping)break;
                     const auto now=clock_ns();
                     if(now>=active_entry_deadline) {
                         if(steamvr_physical_session && prediction.shouldRender && predicted_qpc &&
                            active_entry_deadline<*predicted_qpc-250'000 && now<*predicted_qpc-250'000) {
                             active_window=*predicted_qpc;
                             active_entry_deadline=*predicted_qpc-250'000;
                         } else break;
                     }
                     if(prepared.empty()) {
                         const bool replay_budget=readiness_deadline==replay_cutoff || now<replay_cutoff;
                         if(replay_budget && prediction.shouldRender && now<active_entry_deadline && pin_held_locked()) {
                             pinned_replay=true;
                             break;
                         }
                         if(wait_deadline<cutoff && now<cutoff) {
                             wait_deadline=cutoff;
                             continue;
                         }
                         if(steamvr_physical_session && prediction.shouldRender && predicted_qpc) {
                             const auto horizon_cutoff=*predicted_qpc-1'250'000;
                             if(wait_deadline<horizon_cutoff && now<horizon_cutoff) {
                                 if(!idle_recorded) {
                                     ++independent_idle_count;
                                     if(!clean_cap_proven)note_independent_clean_starved_locked(now);
                                     if(options.trace)options.trace(68,0,now,reserve.reserve());
                                     idle_recorded=true;
                                 }
                                 wait_deadline=horizon_cutoff;
                                 active_window=*predicted_qpc;
                                 active_entry_deadline=*predicted_qpc-250'000;
                                 continue;
                             }
                         }
                         break;
                     }
                     packet=std::move(prepared.front());prepared.pop_front();
                     if(options.independent_pacing && packet->clean_bypass && !options.hold_shared_sink_until_end) {
                         const bool has_prepared_next=!prepared.empty() && prepared.front()->clean_bypass;
                         bool has_ready_preparing=false;
                         if(!has_prepared_next) {
                             if(const auto next=independent_preparing.lock();
                                next && next!=packet && next->clean_bypass &&
                                (next->source_ready.load(std::memory_order_acquire) ||
                                 (next->used_producer_copy && d12() && ready12 &&
                                  ready12->GetCompletedValue()!=UINT64_MAX &&
                                  ready12->GetCompletedValue()>=next->ready)))
                                 has_ready_preparing=true;
                         }
                         if(has_prepared_next || has_ready_preparing) {
                             // A newer ready frame is already waiting behind this one: the producer
                             // is at/above headset cap, so exit sub-cap mode and restore pending < 1
                             // backpressure immediately (even when grid-paced delivery is near cutoff).
                             clean_cap_proven=true;
                             independent_clean_subcap_until_ns.store(0,std::memory_order_release);
                         }
                         if(has_prepared_next ||
                            (has_ready_preparing && !idle_recorded && !superseded_this_cycle && now+1'500'000<cutoff)) {
                             superseded_clean=true;
                             superseded_this_cycle=true;
                         }
                     }}
                    if(readiness_deadline>cutoff && packet->prepared_at>=cutoff && tracing())
                        options.trace(106,packet->sequence,packet->prepared_at,window);
                    if(packet->copy_owns_sources)pending_samples.push_back({packet});
                    if(!pending_samples.empty()) {
                        packet->deadline_observed=true;
                    } else if(packet->independent_due && !packet->deadline_observed.exchange(true)) {
                        observe_lateness(packet->independent_available_at,packet->independent_due,physical,packet->recovery,d11_binding_handoff(*packet));
                        independent_reserve=reserve.reserve();
                        packet->deadline_observed=true;
                    }
                    result=release_prepared(*packet);
                    if(XR_FAILED(result)){if(!stopping)fail(result,"independent_release_prepared");retire(packet);fifo->retire();packet.reset();break;}
                    if(superseded_clean) {
                        packet->deadline_observed=true;
                        if(options.trace)options.trace(112,packet->sequence,packet->prepared_at,clock_ns());
                        if(packet->delivery)packet->delivery->discarded();
                        retire(packet);fifo->retire();
                        packet.reset();superseded_clean=false;
                        continue;
                    }
                    constexpr XrDuration kOsrClockDriftAllowanceNs=1'000'000;
                    const auto last_display=last_end_display.load();
                    const bool behind_displayed=packet->content_time<=last_display;
                    const bool behind_prev_wait=prev_wait_prediction>kOsrClockDriftAllowanceNs &&
                        packet->content_time<prev_wait_prediction-kOsrClockDriftAllowanceNs;
                    const bool too_old_for_slot=prediction.predictedDisplayTime>physical+physical/2 &&
                        packet->content_time<prediction.predictedDisplayTime-physical-physical/2;
                    const bool stale_pose=packet->content_time && (behind_displayed || behind_prev_wait || too_old_for_slot);
                    if(stale_pose && options.trace)options.trace(95,packet->sequence,packet->content_time,
                        behind_displayed?last_display:(behind_prev_wait?prev_wait_prediction:prediction.predictedDisplayTime));
                    const auto expired_at=clock_ns();
                    if(!stale_pose && !packet->expired_by_director.load() &&
                        !(superseded_independent_batch(*packet) &&
                          independent_expired(packet->independent_due,expired_at,
                              independent_allowance(*packet,reserve.reserve()),physical)))break;
                    if(!stale_pose && !packet->expired_by_director.load() && !packet->copy_owns_sources &&
                        !d11_binding_handoff(*packet) &&
                        packet->independent_due && packet->prepared_at>packet->independent_available_at) {
                        const auto first_due=packet->independent_due-std::clamp(packet->recovery.scheduled_offset,std::int64_t{},physical*5);
                        if(!optional_work_active.load() && first_due>std::max(optional_work_finished.load(),generation_initialized_at.load())) {
                            reserve.observe_delivery_expiry(packet->prepared_at,packet->independent_due,physical,packet->recovery);
                            independent_reserve=reserve.reserve();
                        }
                    }
                    retire_expired(packet);packet.reset();
                }
                if(XR_FAILED(result)){if(pinned_replay)unpin_held();break;}
                if(stopping){if(pinned_replay)unpin_held();break;}
                if(!packet) {
                    if(!idle_recorded) {
                        const auto idle_at=clock_ns();
                        ++independent_idle_count;
                        if(!clean_cap_proven)note_independent_clean_starved(idle_at);
                        if(options.trace)options.trace(68,0,idle_at,reserve.reserve());
                    }
                    ++consecutive_idle_replays;
                    // Call xrBeginFrame immediately before xrEndFrame so we
                    // never hold an open begun cycle or emit XR_FRAME_DISCARDED.
                    XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
                    result=options.real.begin(options.real.session,&begin);
                    if(XR_FAILED(result)){if(pinned_replay)unpin_held();if(!stopping)fail(result,"independent_begin_idle");break;}
                    have_waited_cycle=false;begun=true;
                    if(pinned_replay) {
                        auto end=held->info;end.displayTime=prediction.predictedDisplayTime;
                        const auto entered=clock_ns();
                        result=options.real.end(options.real.session,&end);begun=false;
                        const auto replay_done=clock_ns();
                        if(result==XR_SUCCESS) {
                            last_end_duration_ns=std::max<std::int64_t>(0,replay_done-entered);
                            cycle.handed=entered;
                            observe_vdxr_end_block(replay_done-entered,ready_wait_ns);
                            if(end.displayTime>last_end_display.load())last_end_display=end.displayTime;
                            if(prediction.predictedDisplayTime>last_end_prediction.load())
                                last_end_prediction=prediction.predictedDisplayTime;
                            if(options.virtual_desktop_runtime && vdxr_next_tick>0)
                                vdxr_grid_anchor=vdxr_next_tick;
                        } else {
                            last_end_duration_ns=0;
                        }
                        unpin_held();
                        if(options.trace)options.trace(70,held->sequence,entered,replay_done);
                        if(XR_FAILED(result))held.reset();
                    } else if((!predicted_qpc || *predicted_qpc>clock_ns()+250'000) && prediction.shouldRender && pin_held()) {
                        // Prefer replaying a pinnable held frame over emitting
                        // a 0-layer blank EndFrame on all runtimes.
                        auto end=held->info;end.displayTime=prediction.predictedDisplayTime;
                        const auto entered=clock_ns();
                        result=options.real.end(options.real.session,&end);begun=false;
                        const auto replay_done=clock_ns();
                        if(result==XR_SUCCESS) {
                            last_end_duration_ns=std::max<std::int64_t>(0,replay_done-entered);
                            cycle.handed=entered;
                            observe_vdxr_end_block(replay_done-entered,ready_wait_ns);
                            if(end.displayTime>last_end_display.load())last_end_display=end.displayTime;
                            if(prediction.predictedDisplayTime>last_end_prediction.load())
                                last_end_prediction=prediction.predictedDisplayTime;
                            if(options.virtual_desktop_runtime && vdxr_next_tick>0)
                                vdxr_grid_anchor=vdxr_next_tick;
                        } else {
                            last_end_duration_ns=0;
                        }
                        unpin_held();
                        if(options.trace)options.trace(70,held->sequence,entered,replay_done);
                        if(XR_FAILED(result))held.reset();
                    } else {
                        XrFrameEndInfo empty{XR_TYPE_FRAME_END_INFO};
                        empty.environmentBlendMode=XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
                        auto recovery_time=display_time(prediction);
                        const auto prev_end=last_end_display.load();
                        if(prev_end>0 && recovery_time<=prev_end)recovery_time=prev_end+1;
                        empty.displayTime=recovery_time;
                        const auto end_result=options.real.end(options.real.session,&empty);
                        begun=false;
                        last_end_duration_ns=0;
                        if(XR_SUCCEEDED(end_result)) {
                            if(recovery_time>prev_end)last_end_display=recovery_time;
                        } else if(end_result==XR_ERROR_SESSION_LOST || end_result==XR_ERROR_INSTANCE_LOST ||
                                  end_result==XR_ERROR_SESSION_NOT_RUNNING) {
                            if(!stopping)fail(end_result);
                            break;
                        }
                        if(tracing())options.trace(56,0,clock_ns()-wait_leave,0);
                    }
                    continue;
                }
                consecutive_idle_replays=0;
                const auto base_starved_ns=std::min<std::int64_t>(2'000'000,physical/4);
                if(ready_wait_ns>=base_starved_ns) {
                    ++independent_starved_count;
                    if(!clean_cap_proven)note_independent_clean_starved(clock_ns());
                    // Only escalate the dynamic jitter cushion when a late frame
                    // actually crowds the active replay-grace ceiling (>=60%),
                    // so transient 2-5ms VDXR/Pimax grace saves do not arm +1P
                    // pose latency (wider ATW black borders) needlessly.
                    const auto severe_starved_ns=std::max(base_starved_ns,active_replay_grace*3/5);
                    if(ready_wait_ns>=severe_starved_ns)++independent_severe_starved_count;
                }
                if(clock_ns()>=active_entry_deadline && steamvr_physical_session && prediction.shouldRender &&
                   predicted_qpc && active_entry_deadline<*predicted_qpc-250'000) {
                    active_window=*predicted_qpc;
                    active_entry_deadline=*predicted_qpc-250'000;
                }
                if(clock_ns()>=active_entry_deadline) {
                    retire_expired(packet);
                    // Close the waited cycle cleanly so we never discard it.
                    // On SteamVR, replay the held frame instead of emitting a
                    // 0-layer blank frame whenever a held frame is pinnable.
                    XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
                    result=options.real.begin(options.real.session,&begin);
                    if(XR_FAILED(result)){if(!stopping)fail(result,"independent_begin_late");break;}
                    have_waited_cycle=false;begun=true;
                    if((!predicted_qpc || *predicted_qpc>clock_ns()+250'000) && prediction.shouldRender && pin_held()) {
                        auto end=held->info;
                        auto recovery_time=display_time(prediction);
                        const auto prev_end=last_end_display.load();
                        if(prev_end>0 && recovery_time<=prev_end)recovery_time=prev_end+1;
                        end.displayTime=recovery_time;
                        const auto entered=clock_ns();
                        const auto end_result=options.real.end(options.real.session,&end);
                        const auto end_done=clock_ns();
                        begun=false;
                        unpin_held();
                        if(XR_SUCCEEDED(end_result)) {
                            last_end_duration_ns=std::max<std::int64_t>(0,end_done-entered);
                            if(recovery_time>prev_end)last_end_display=recovery_time;
                            if(prediction.predictedDisplayTime>last_end_prediction.load())
                                last_end_prediction=prediction.predictedDisplayTime;
                            if(options.trace)options.trace(70,held->sequence,entered,end_done);
                        } else {
                            last_end_duration_ns=0;
                            held.reset();
                        }
                    } else {
                        XrFrameEndInfo empty{XR_TYPE_FRAME_END_INFO};
                        empty.environmentBlendMode=XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
                        auto recovery_time=display_time(prediction);
                        const auto prev_end=last_end_display.load();
                        if(prev_end>0 && recovery_time<=prev_end)recovery_time=prev_end+1;
                        empty.displayTime=recovery_time;
                        const auto end_result=options.real.end(options.real.session,&empty);
                        begun=false;
                        last_end_duration_ns=0;
                        if(XR_SUCCEEDED(end_result) && recovery_time>prev_end)last_end_display=recovery_time;
                    }
                    continue;
                }
                // Call xrBeginFrame immediately before xrEndFrame (zero sleep
                // and zero speculative begins inside Begin..End).
                XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
                const auto begin_started=clock_ns();
                const auto begin_enter=options.release_on_d11_binding_submit?begin_started:0;
                result=options.real.begin(options.real.session,&begin);
                if(XR_FAILED(result)){if(!stopping)fail(result,"independent_begin");retire(packet);fifo->retire();break;}
                have_waited_cycle=false;begun=true;
                const auto begun_at=clock_ns();
                auto end=packet->info;
                constexpr XrDuration kOsrClockDriftAllowanceNs=1'000'000;
                XrTime target_display_time=packet->content_time?packet->content_time:prediction.predictedDisplayTime;
                if(packet->content_time && prev_wait_prediction>0 &&
                   target_display_time<=prev_wait_prediction &&
                   prev_wait_prediction-target_display_time<=kOsrClockDriftAllowanceNs)
                    target_display_time=prev_wait_prediction+1;
                end.displayTime=target_display_time;
                if(!prediction.shouldRender){end.layerCount=0;end.layers=nullptr;}
                const auto entered=clock_ns();result=options.real.end(options.real.session,&end);
                if(result==XR_SUCCESS && end.layerCount){
                    cycle.handed=entered;
                    cycle.pair_head=packet->phase_head;
                    cycle.protect_next=packet->recovery.protect_next_output ||
                        ((streaming_physical_clock || steamvr_end_grid_active) && wait_cost<1'000'000);
                }
                const auto returned=clock_ns();begun=false;
                last_end_duration_ns=(result==XR_SUCCESS && end.layerCount)
                    ? std::max<std::int64_t>(0,returned-entered) : 0;
                if(result==XR_SUCCESS)observe_vdxr_end_block(returned-entered,ready_wait_ns);
                finish_binding_end(*packet);
                if(pending_samples.empty() && result==XR_SUCCESS && end.layerCount && packet->independent_due &&
                    !interrupted_slot(packet->independent_due,d11_binding_handoff(*packet))) {
                    if(independent_ready_residence.load()<=physical/2+2'000'000)
                        reserve.delivered(std::max(packet->independent_available_at,packet->prepared_at),
                            packet->independent_due+reserve.reserve(),entered,physical,packet->recovery.accelerated);
                    independent_reserve=reserve.reserve();
                }
                if(result==XR_SUCCESS && end.layerCount) {
                    last_binding_handoff=d11_binding_handoff(*packet)?entered:0;
                    if(packet->copy_owns_sources)pending_samples.back().entered=entered;
                    else if(pending_samples.empty())record_residence(*packet,entered,packet->prepared_at,physical);
                    ++independent_delivered_count;
                }
                observe_capture(*packet,end,result,entered,returned);
                if(packet->delivery)packet->delivery->completed(result==XR_SUCCESS && end.layerCount,
                    entered,returned,prediction_qpc(prediction).value_or(0),packet->prepared_at);
                if(options.accepted_output && result==XR_SUCCESS && end.layerCount)options.accepted_output(returned);
                if(result==XR_SUCCESS && end.layerCount)remember(packet);
                if(options.trace) {
                    options.trace(93,packet->sequence,prediction.predictedDisplayTime,packet->content_time);
                    options.trace(94,packet->sequence,packet->info.displayTime,packet->clean_bypass);
                    if(begin_enter && d11_binding_handoff(*packet)) {
                        options.trace(108,packet->sequence,begin_enter,begun_at);
                        options.trace(109,packet->sequence,granted,0);
                    }
                    options.trace(60,packet->sequence,wait_enter,wait_leave);
                    options.trace(61,packet->sequence,entered,packet->prepared_at);
                    options.trace(62,packet->sequence,reserve.reserve(),reserve.take_refill());
                    if(pending_samples.empty())options.trace(63,packet->sequence,packet->independent_available_at,packet->independent_due);
                    options.trace(64,packet->sequence,std::max(std::int64_t{},granted-wait_leave),wait_leave-wait_enter);
                    options.trace(65,packet->sequence,cap,physical*cap);
                    options.trace(67,packet->sequence,packet->independent_due+reserve.reserve(),entered);
                    options.trace(71,packet->sequence,use_grid?cadence.target():wait_leave,cadence.lead());
                    options.trace(72,packet->sequence,active_window,entered);
                    if(packet->recovery.protect_next_output)
                        options.trace(97,packet->sequence,std::max(std::int64_t{},granted-entry_checked),use_grid?1:0);
                    if(granted<spaced)options.trace(98,packet->sequence,spaced,cutoff);
                }
                if(XR_SUCCEEDED(result)){
                    last_end_display=end.displayTime;
                    if(packet->clean_bypass)last_clean_delivery_ns=returned;
                    if(options.virtual_desktop_runtime && vdxr_next_tick>0)
                        vdxr_grid_anchor=vdxr_next_tick;
                    trace(2,packet->sequence);
                }
                result=drop_refused_frame(packet->sequence,result,packet->content_time>0);
                if(XR_FAILED(result) && !stopping)fail(result,"independent_end");
                retire(packet,prediction.predictedDisplayTime);record_cycle.done=true;fifo->retire();
                if(XR_FAILED(result))break;
            }
        }catch(...){if(!stopping)fail(XR_ERROR_RUNTIME_FAILURE,"independent_exception");}
        if(begun) {
            XrFrameEndInfo empty{XR_TYPE_FRAME_END_INFO};empty.displayTime=prediction.predictedDisplayTime;
            empty.environmentBlendMode=XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
            options.real.end(options.real.session,&empty);
        }
        stopping=true;changed.notify_all();
        if(waiter.joinable())waiter.join();
        std::optional<WaitResult> remaining=std::move(pending_seed_wait);
        bool skip_unused_destroy_balance=false;
        {std::scoped_lock lock(mutex);
         if(!remaining)remaining=std::move(wait_result);
         wait_result.reset();wait_job.reset();
         skip_unused_destroy_balance=destroying_session && accepted_packets==0;}
        if(have_waited_cycle && !skip_unused_destroy_balance) {
            XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
            if(XR_SUCCEEDED(options.real.begin(options.real.session,&begin))) {
                XrFrameEndInfo empty{XR_TYPE_FRAME_END_INFO};empty.environmentBlendMode=XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
                empty.displayTime=display_time(prediction);options.real.end(options.real.session,&empty);
            }
        } else if(remaining && XR_SUCCEEDED(remaining->result) && !skip_unused_destroy_balance) {
            XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
            if(XR_SUCCEEDED(options.real.begin(options.real.session,&begin))) {
                XrFrameEndInfo empty{XR_TYPE_FRAME_END_INFO};empty.environmentBlendMode=XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
                empty.displayTime=display_time(remaining->prediction);options.real.end(options.real.session,&empty);
            }
        }
    }
    void run() noexcept {
        if(options.independent_pacing){run_independent();return;}
        if(options.native_frame_contract && !options.native_director_only){run_native_contract();return;}
        bool waited=false,begun=false;
        last_end_display.store(0);
        last_end_prediction=0;
        XrFrameState prediction{XR_TYPE_FRAME_STATE};
        try {
            PrivateOutputSchedule schedule;
            PrivatePhysicalSchedule slots;
            PrivatePacingBuffer buffer;
            PrivatePacingBuffer director_buffer;
            std::uint64_t director_buffer_epoch{};
            std::int64_t director_buffer_target{},director_buffer_period{};
            TwoOutputSchedule framework_clock;
            std::int64_t framework_shift{},buffer_period{},last_buffer_target{};
            using BufferClock=TwoOutputSchedule::Clock;
            const auto point=[](std::int64_t at){return BufferClock::time_point(
                std::chrono::duration_cast<BufferClock::duration>(std::chrono::nanoseconds(at)));};
            const auto ticks=[](auto at){return std::chrono::duration_cast<std::chrono::nanoseconds>(at.time_since_epoch()).count();};
            const auto buffered_clock=[&](PrivatePhysicalClock clock) {
                // Apply the retained offset to each RAW observation, once.
                // Small learning steps move the phase by their exact duration,
                // rather than skipping a whole display slot for every step.
                if(buffered.load())clock.at+=buffer.reserve();
                return slots.clock(clock,!buffered.load() && stable_phase.load(std::memory_order_relaxed));
            };
            std::int64_t last_handoff{};
            std::uint64_t applied_policy{};
            // Request the runtime cycle near its actual handoff, not at the
            // start of an entire refresh/preparation interval. Reserve only
            // Wait/Begin/Release cost and its measured positive variation.
            // Preparation remains independent of the native entry forecast.
            PrivateRuntimeBudget runtime_budget;
            auto result=XR_SUCCESS;
            if(!post_wait(0,false))result=XR_ERROR_SESSION_NOT_RUNNING;
            auto seed=XR_SUCCEEDED(result)?take_wait():std::optional<WaitResult>{};
            if(seed){prediction=seed->prediction;result=seed->result;waited=XR_SUCCEEDED(result);}
            else result=XR_ERROR_SESSION_NOT_RUNNING;
            // Seed the producer's virtual clock, then close this empty cycle
            // immediately. Holding the seed Wait until a level finishes loading
            // would make the first content prediction arbitrarily old.
            XrFrameBeginInfo seed_begin{XR_TYPE_FRAME_BEGIN_INFO};
            if(XR_SUCCEEDED(result))result=options.real.begin(options.real.session,&seed_begin);
            if(XR_SUCCEEDED(result)) {
                waited=false;begun=true;
                XrFrameEndInfo seed_end{XR_TYPE_FRAME_END_INFO};
                seed_end.environmentBlendMode=XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
                seed_end.displayTime=prediction.predictedDisplayTime;
                result=options.real.end(options.real.session,&seed_end);begun=false;
            }
            if(XR_FAILED(result) && !stopping)fail(result);
            if(!stopping && !post_wait(0))fail(XR_ERROR_CALL_ORDER_INVALID);
            while(!stopping) {
                // Ordinary OFXR overlaps native Wait with preparation. RIFE
                // waits for the prepared FIFO head instead: paired GPU work
                // must not age a native cycle before its image can be used.
                {std::unique_lock lock(mutex);changed.wait(lock,[&]{return stopping || pending;});if(stopping)break;}
                const auto physical=period(prediction.predictedDisplayPeriod);
                schedule.period(physical);
                if(buffer_period!=physical) {buffer={};framework_clock={};framework_shift=last_buffer_target=0;buffer_period=physical;}
                buffer.period(physical);
                if(director_enabled.load() && options.physical_clock)if(auto clock=options.physical_clock())buffered_clock(*clock);
                const bool diagnostic=tracing();
                auto clock=take_wait();if(!clock)break;
                prediction=clock->prediction;result=clock->result;
                auto wait_enter=clock->entered,wait_leave=clock->returned;
                std::shared_ptr<Packet> packet;
                const auto take_prepared=[&] {
                    std::unique_lock lock(mutex);
                    changed.wait(lock,[&]{return stopping || !prepared.empty();});
                    if(stopping)return false;
                    packet=std::move(prepared.front());prepared.pop_front();return true;
                };
                std::int64_t release_enter{},release_leave{};
                bool released_early=false;
                if(XR_SUCCEEDED(result)) {
                    waited=true;
                    if(buffered.load() || (options.native_director_only && director_enabled.load())) {
                        if(!take_prepared())break;
                        if(packet->adaptive_buffer || (options.native_director_only && packet->director)) {
                            // Only this FIFO head is released. The next image
                            // can now be acquired/copied while native Begin
                            // blocks; it remains unreleased until its own turn.
                            release_enter=clock_ns();result=release_prepared(*packet);
                            release_leave=clock_ns();released_early=XR_SUCCEEDED(result);
                            if(diagnostic)options.trace(35,packet->sequence,release_enter,release_leave);
                        }
                    }
                }
                const auto begin_enter=clock_ns();
                if(XR_SUCCEEDED(result)) {
                    XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
                    result=options.real.begin(options.real.session,&begin);
                    if(XR_SUCCEEDED(result)){waited=false;begun=true;}
                }
                if(XR_FAILED(result)) {
                    // Publish failure before releasing admission: a draining
                    // producer must not observe successful retirement first.
                    fail(result);
                    if(packet){retire(packet);fifo->retire();}
                    break;
                }
                auto begun_at=clock_ns();
                const auto initial_begin_enter=begin_enter,initial_begin_leave=begun_at;
                if(!packet && !take_prepared())break;
                const bool directed=packet->director;
                const bool phased=packet->rife_handoff && clock->packet==packet->sequence && clock->handoff>0;
                std::int64_t witnessed_gate{};
                if(packet->rife_handoff){
                    const auto cost=wait_leave-wait_enter+begun_at-begin_enter+release_leave-release_enter;
                    if(rife_gate_period.load()!=physical){rife_gate_at=0;rife_gate_period=physical;}
                    const auto blocked=std::max(wait_leave-wait_enter,begun_at-begin_enter);
                    if(blocked>physical/8 && blocked<physical*2 && packet->prepared_at<=wait_enter){
                        witnessed_gate=begun_at;
                        if(diagnostic)options.trace(47,packet->sequence,begun_at,blocked);
                    }
                    if(diagnostic){
                        if(phased)options.trace(46,packet->sequence,clock->handoff,static_cast<std::int64_t>(clock->slot));
                        options.trace(48,packet->sequence,cost,0);
                    }
                }
                if(diagnostic)options.trace(33,packet->sequence,initial_begin_enter,initial_begin_leave);
                if(options.native_director_only && directed) {
                    // Director-only native policy. The V819 Framework branch
                    // below remains the reference, including its Buffer clock.
                    if(packet->policy_epoch!=director_buffer_epoch || director_buffer_period!=physical) {
                        director_buffer={};director_buffer_target=0;
                        director_buffer_epoch=packet->policy_epoch;
                        director_buffer_period=physical;
                    }
                    director_buffer.period(physical);
                    const auto refill=packet->adaptive_buffer?director_buffer.take_refill():0;
                    if(diagnostic && refill)
                        options.trace(30,packet->sequence,director_buffer.reserve(),refill);
                    bool early{};
                    {std::scoped_lock lock(mutex);
                     early=!ready_clock.load() && stabilization_active && prediction.shouldRender &&
                         options.native_adaptive_wait_lookahead && refresh_wait_policy.enabled(clock_ns());}
                    // A normal Wait can return immediately after preparation
                    // held the prior clock for an entire pair. Do not drain the
                    // two ready images into SteamVR a millisecond apart.
                    // Refill only the newly learned increment. The ordinary
                    // handoff chain/FIFO retains that margin; do not charge the
                    // historical reserve to every already-ready output.
                    const auto deadline=phased?std::max(clock_ns(),clock->handoff):(early?clock_ns():std::max(clock_ns(),last_handoff+physical))+refill;
                    const auto renewal_started=clock_ns();
                    unsigned renewed{};
                    while(!stopping && prediction.shouldRender && !renewals_stalled() &&
                      !renewal_budget_exhausted(renewed,renewal_started,packet->sequence,prediction)) {
                        const auto at=prediction_qpc(prediction);
                        const auto handoff=std::max(clock_ns(),deadline);
                        // SteamVR's prediction may be several periods ahead,
                        // while the submission cycle obtained before a long
                        // GPU preparation is already old. Refresh that cycle
                        // after a whole physical interval, not just when the
                        // far-future display timestamp itself expires.
                        const bool old_cycle=packet->prepared_at-wait_leave>=physical;
                        if(!old_cycle && (!at || *at>handoff+PrivateOutputSchedule::preparation_lead))break;
                        if(diagnostic)options.trace(old_cycle?40:23,packet->sequence,at.value_or(0),handoff);
                        if(renewed && renewed%8==0 && !sleep_until(clock_ns()+physical,1'250'000))break;
                        if(!post_wait(0,false)){result=XR_ERROR_CALL_ORDER_INVALID;break;}
                        auto fresh=take_wait();if(!fresh){result=XR_ERROR_SESSION_NOT_RUNNING;break;}
                        result=fresh->result;if(XR_FAILED(result))break;
                        prediction=fresh->prediction;waited=true;
                        wait_enter=fresh->entered;wait_leave=fresh->returned;
                        XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};const auto entered=clock_ns();
                        result=options.real.begin(options.real.session,&begin);
                        if(XR_FAILED(result))break;
                        waited=false;begun=true;begun_at=clock_ns();++renewed;
                        if(diagnostic)options.trace(33,packet->sequence,entered,begun_at);
                        if(renewal_stalled(*fresh,physical,packet->sequence,begun_at))break;
                    }
                    if(stopping || XR_FAILED(result)) {
                        if(!stopping)fail(result);retire(packet);fifo->retire();break;
                    }
                    if(diagnostic) {
                        options.trace(7,packet->sequence,wait_enter,0);options.trace(6,packet->sequence,wait_leave,0);
                        options.trace(24,packet->sequence,prediction_qpc(prediction).value_or(0),renewed);
                        options.trace(38,packet->sequence,early?1:0,early?1:0);
                        options.trace(39,packet->sequence,deadline,std::max(std::int64_t{},deadline-clock_ns()));
                        if(packet->adaptive_buffer)options.trace(31,packet->sequence,deadline,deadline-packet->prepared_at);
                    }
                    // Qualified full refresh may overlap one future Wait. In
                    // normal mode post only after End. Neither changes images.
                    if(early) {
                        {std::scoped_lock lock(mutex);++content_wait_jobs;}
                        if(!post_wait(0,false)){if(!stopping)fail(XR_ERROR_CALL_ORDER_INVALID);retire(packet);fifo->retire();break;}
                    }
                    auto end=packet->info;end.displayTime=prediction.predictedDisplayTime;
                    if(!prediction.shouldRender){end.layerCount=0;end.layers=nullptr;}
                    if(options.trace)options.trace(3,packet->sequence,end.displayTime,prediction.predictedDisplayTime);
                    const auto source_sleep_started=clock_ns();
                    if(!sleep_until(deadline,1'250'000)){retire(packet);fifo->retire();break;}
                    packet->spare_ns+=clock_ns()-source_sleep_started;
                    const auto entered=clock_ns();if(packet->batch_credit)if(auto observer=output_started.load())(*observer)(entered);
                    result=options.real.end(options.real.session,&end);const auto returned=clock_ns();begun=false;
                    if(witnessed_gate)rife_gate_at=witnessed_gate;
                    observe_capture(*packet,end,result,entered,returned);
                    if(packet->adaptive_buffer && result==XR_SUCCESS && end.layerCount) {
                        auto late=std::max(std::int64_t{},returned-deadline);
                        if(director_buffer_target && !refill)
                            late=std::max(late,std::max(packet->prepared_at,
                                begun_at+PrivateRuntimeBudget::presentation_margin)-(director_buffer_target+physical));
                        // The same near-refresh learner as Framework/VDXR;
                        // never learn the intentional refill as new jitter.
                        const auto added=refill?0:director_buffer.observe(returned,returned-late);
                        director_buffer_target=deadline;
                        if(diagnostic && added)options.trace(29,packet->sequence,director_buffer.reserve(),added);
                    }
                    if(packet->delivery)packet->delivery->completed(result==XR_SUCCESS && end.layerCount,
                        entered,returned,prediction_qpc(prediction).value_or(0),packet->prepared_at);
                    if(options.accepted_output && result==XR_SUCCESS && end.layerCount)options.accepted_output(returned);
                    if(!options.independent_pacing && std::exchange(packet->batch_credit,false))notify_output_retired(entered,
                        packet->copy_ns+release_leave-release_enter,packet->first_output_target,packet->spare_ns);
                    last_handoff=entered;
                    if(options.trace)options.trace(8,packet->sequence,entered,0);
                    if(XR_SUCCEEDED(result))trace(2,packet->sequence);
                    result=drop_refused_frame(packet->sequence,result);
                    if(XR_SUCCEEDED(result) && !early && !post_wait(0))result=XR_ERROR_CALL_ORDER_INVALID;
                    if(XR_FAILED(result))fail(result);
                    retire(packet);fifo->retire();if(XR_FAILED(result))break;
                    continue;
                }
                if(packet->policy_epoch!=applied_policy) {
                    // A live bypass round-trip must not revive an old phase,
                    // work floor or adaptive delay. Native/image owners stay.
                    schedule={};slots={};buffer={};framework_clock={};framework_shift=last_buffer_target=0;schedule.period(physical);
                    if(last_handoff){schedule.runtime_ready(last_handoff,0);schedule.delivered(last_handoff);}
                    if(directed && options.physical_clock)
                        if(auto clock=options.physical_clock())buffered_clock(*clock);
                    applied_policy=packet->policy_epoch;
                }
                buffer.period(physical);
                bool buffer_refilled=false;
                if(packet->adaptive_buffer) {
                    const auto refill=buffer.take_refill();
                    if(refill) {
                        buffer_refilled=true;
                        // No source/GPU/UI/admission lock is held. The preparer
                        // fills the extra credit while this one-time reserve grows.
                        if(diagnostic)options.trace(30,packet->sequence,buffer.reserve(),refill);
                        if(!directed)framework_shift+=refill;
                        else if(!slots.valid())schedule.runtime_ready(schedule.deadline()+refill,0);
                    }
                }
                // All copies/fences are complete. Commit only this FIFO head's
                // real images; a later prepared image remains unreleased until
                // its turn, so it cannot replace this frame's scene or overlay.
                if(!released_early) {
                    release_enter=clock_ns();result=release_prepared(*packet);release_leave=clock_ns();
                }
                if(XR_FAILED(result)){fail(result);retire(packet);fifo->retire();break;}
                // Do not charge the prepared-FIFO wait to native work. Starting
                // native entry earlier changes neither producer nor End cadence.
                std::int64_t deadline{};
                if(directed) {
                    runtime_budget.observe(wait_leave-wait_enter+begun_at-begin_enter+release_leave-release_enter,physical);
                    if(diagnostic)options.trace(15,packet->sequence,release_enter,release_leave-release_enter);
                    // Only fully prepared packets reach this thread. Arrival time,
                    // not a rounded refresh slot, supplies the exact late hold.
                    // Fallback keeps its existing bounded pair refill. Buffer
                    // capacity changes admission, never the temporal policy.
                    const auto ready_at=packet->source_ready_at.load(std::memory_order_acquire);
                    const auto refill=slots.valid()?0:schedule.input_ready(ready_at,2);
                    if(diagnostic && refill)options.trace(11,packet->sequence,ready_at,refill);
                    if(!slots.valid())schedule.ready(packet->prepared_at);
                    // Reserve headroom for native Wait/Begin, not for a later GPU
                    // completion. Recharging it after every late copy adds a fresh
                    // 1.1ms pause to otherwise ready native cycles (V590 regression).
                    const auto margin=slots.valid()?0:schedule.runtime_ready(begun_at,PrivateRuntimeBudget::presentation_margin);
                    if(diagnostic && margin)options.trace(17,packet->sequence,begun_at,margin);
                    if(slots.valid()) {
                        slots.adopt_handoff(last_handoff);
                        deadline=slots.claim(packet->accepted_at,packet->prepared_at,begun_at,
                            clock_ns(),PrivateRuntimeBudget::presentation_margin);
                        if(diagnostic) {
                            options.trace(19,packet->sequence,packet->accepted_at+slots.delay(),slots.delay());
                            options.trace(20,packet->sequence,deadline,static_cast<std::int64_t>(slots.slot()));
                            options.trace(21,packet->sequence,packet->work_ns,0);
                        }
                    } else deadline=schedule.deadline();
                    // After sparse inputs SteamVR can complete Wait with an already
                    // expired native cycle. Advancing only End.displayTime does not
                    // advance that cycle: the runtime can supersede its submission.
                    // Keep the SAME owned FIFO packet and renew only the unsubmitted
                    // native clock. Begin without a prior End is the OpenXR-defined
                    // XR_FRAME_DISCARDED path; no source frame or layer is discarded.
                    // Do this before posting lookahead, so the worker remains the
                    // sole Wait caller and Begin/End stay serialized here.
                    const auto renewal_started=clock_ns();
                    unsigned renewed{};
                    bool renewed_window{};
                    while(!stopping && prediction.shouldRender && !renewals_stalled() &&
                      !renewal_budget_exhausted(renewed,renewal_started,packet->sequence,prediction)) {
                        const auto at=prediction_qpc(prediction);
                        if(!at)break;
                        const auto target=std::max(clock_ns(),deadline);
                        bool window_renewal{};
                        if(*at>target+PrivateOutputSchedule::preparation_lead) {
                            // Cover the physical display edge targeted by this
                            // early handoff, not a whole extra refresh after it.
                            // Renewing a valid 9ms horizon at90Hz needlessly
                            // discards its Begin and can consume an entire slot.
                            // Some runtimes cannot extend that horizon on demand:
                            // accept a still-current replacement instead of spinning.
                            if(!slots.valid() ||
                                PrivatePhysicalSchedule::prediction_covers_display(*at,target) || renewed_window)break;
                            renewed_window=window_renewal=true;
                        }
                        if(diagnostic)options.trace(window_renewal?25:23,packet->sequence,*at,
                            window_renewal?target+PrivatePhysicalSchedule::handoff_lead+
                                PrivateOutputSchedule::preparation_lead:deadline);
                        if(renewed && renewed%8==0 && !sleep_until(clock_ns()+physical,1'250'000))break;
                        if(!post_wait(0,false)){result=XR_ERROR_CALL_ORDER_INVALID;break;}
                        auto fresh=take_wait();
                        if(!fresh){result=XR_ERROR_SESSION_NOT_RUNNING;break;}
                        result=fresh->result;if(XR_FAILED(result))break;
                        prediction=fresh->prediction;waited=true;
                        wait_enter=fresh->entered;wait_leave=fresh->returned;
                        const auto entered=clock_ns();
                        XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
                        result=options.real.begin(options.real.session,&begin);
                        if(XR_FAILED(result))break;
                        waited=false;begun=true;begun_at=clock_ns();++renewed;
                        runtime_budget.observe(wait_leave-wait_enter+begun_at-entered,physical);
                        if(slots.valid()) {
                            if(options.physical_clock)if(auto c=options.physical_clock())buffered_clock(*c);
                            deadline=slots.claim(packet->accepted_at,packet->prepared_at,begun_at,
                                clock_ns(),PrivateRuntimeBudget::presentation_margin);
                        } else {
                            schedule.runtime_ready(begun_at,PrivateRuntimeBudget::presentation_margin);
                            deadline=schedule.deadline();
                        }
                        if(renewal_stalled(*fresh,physical,packet->sequence,begun_at))break;
                    }
                    if(stopping || XR_FAILED(result)) {
                        if(!stopping)fail(result);
                        retire(packet);fifo->retire();break;
                    }
                    if(diagnostic) {
                        options.trace(7,packet->sequence,wait_enter,0);options.trace(6,packet->sequence,wait_leave,0);
                        options.trace(16,packet->sequence,begun_at,runtime_budget.lead(physical));
                        if(slots.valid())options.trace(20,packet->sequence,deadline,static_cast<std::int64_t>(slots.slot()));
                        options.trace(24,packet->sequence,prediction_qpc(prediction).value_or(0),renewed);
                    }
                } else {
                    // Retain the same fixed intended cadence as Legacy VDXR,
                    // rather than using the extra credit only as a queue limit.
                    // The runtime still supplies every real prediction/Begin.
                    if(phased)deadline=clock->handoff;
                    else if(packet->adaptive_buffer) {
                        deadline=ticks(framework_clock.claim(point(clock_ns()-framework_shift),std::chrono::nanoseconds(physical)))+framework_shift;
                        if(!sleep_until(std::max(std::int64_t{},deadline-1'250'000),std::min<std::int64_t>(1'250'000,physical/8))) {
                            retire(packet);fifo->retire();break;
                        }
                    } else if(packet->aer_optical_handoff) {
                        // Fast optical AER prepares two alternating-eye packets
                        // before native Wait applies backpressure. Give each
                        // packet one physical period; rebase late input rather
                        // than delivering its successor in a catch-up burst.
                        deadline=std::max(clock_ns(),last_handoff+physical);
                        if(diagnostic)options.trace(49,packet->sequence,deadline,
                            std::max(std::int64_t{},deadline-clock_ns()));
                    }
                    // Framework bypass still needs a live native XR cycle.
                    // GPU preparation may outlive the Wait already in flight.
                    // Renew only that expired Begin; retain the same FIFO image
                    // and never introduce the director's pacing/delay here.
                    const auto renewal_started=clock_ns();
                    unsigned renewed{};
                    while(!stopping && prediction.shouldRender && !renewals_stalled() &&
                      !renewal_budget_exhausted(renewed,renewal_started,packet->sequence,prediction)) {
                        const auto at=prediction_qpc(prediction);
                        if(!at || *at>std::max(clock_ns(),deadline)+PrivateOutputSchedule::preparation_lead)break;
                        if(diagnostic)options.trace(23,packet->sequence,*at,clock_ns());
                        if(renewed && renewed%8==0 && !sleep_until(clock_ns()+physical,1'250'000))break;
                        if(!post_wait(0,false)){result=XR_ERROR_CALL_ORDER_INVALID;break;}
                        auto fresh=take_wait();
                        if(!fresh){result=XR_ERROR_SESSION_NOT_RUNNING;break;}
                        result=fresh->result;if(XR_FAILED(result))break;
                        prediction=fresh->prediction;waited=true;
                        wait_enter=fresh->entered;wait_leave=fresh->returned;
                        XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
                        result=options.real.begin(options.real.session,&begin);
                        if(XR_FAILED(result))break;
                        waited=false;begun=true;begun_at=clock_ns();++renewed;
                        if(renewal_stalled(*fresh,physical,packet->sequence,begun_at))break;
                    }
                    if(stopping || XR_FAILED(result)) {
                        if(!stopping)fail(result);
                        retire(packet);fifo->retire();break;
                    }
                    if(diagnostic) {
                        options.trace(7,packet->sequence,wait_enter,0);
                        options.trace(6,packet->sequence,wait_leave,0);
                        options.trace(28,packet->sequence,begun_at,0); // no director pacing
                        options.trace(24,packet->sequence,prediction_qpc(prediction).value_or(0),renewed);
                    }
                }
                if(diagnostic && packet->adaptive_buffer)
                    options.trace(31,packet->sequence,deadline,deadline-packet->prepared_at);
                // Wait for the next cycle may overlap this frame's handoff.
                // Begin/End remain exclusively serialized on this consumer;
                // the worker needs accepted owned input before entering Wait,
                // and may overlap that input's independent GPU preparation.
                if(!phased && !post_wait(directed?deadline+physical-runtime_budget.lead(physical)-
                        // A small initial native lookahead lets a near-refresh
                        // pipeline enter the learner's operating range. This
                        // advances Wait only; it never delays End or adds a
                        // per-packet latency floor before anything is learned.
                        (packet->adaptive_buffer?std::max<std::int64_t>(500'000,buffer.reserve()):0):0)) {
                    if(!stopping)fail(XR_ERROR_CALL_ORDER_INVALID);
                    retire(packet);fifo->retire();break;
                }
                // Only the residual time remains. A late completed copy moves
                // the phase by its exact overrun; it never causes a catch-up burst.
                // Prepare the final call 100us before its handoff edge. The
                // physical schedule places that edge 1ms before headset vsync;
                // consecutive slots still advance by the exact physical period.
                if(!stopping && (!directed || sleep_until(std::max(std::int64_t{},deadline-PrivateOutputSchedule::preparation_lead),std::min<std::int64_t>(1'250'000,physical/8)))) {
                    auto end=packet->info;
                    // Use this cycle's runtime phase. A prediction which aged
                    // through a long prior End advances whole display periods.
                    std::int64_t observed_display{};
                    if(directed)end.displayTime=display_time(prediction,packet->delivery?&observed_display:nullptr);
                    else {
                        end.displayTime=prediction.predictedDisplayTime;
                        // Same content instant as the previous frame: the same
                        // slot time, so the runtime reprojects both from one pose.
                        if(packet->pair_previous && last_end_display.load())end.displayTime=last_end_display.load();
                        // A content time no later than the previous frame's predicted
                        // display time is refused by SteamVR (XR_ERROR_TIME_INVALID,
                        // Dead Island 2 2026-11-02 22:11, 4 us before it): such a late
                        // frame keeps its own slot.
                        if(packet->content_time>0 && packet->content_time>last_end_prediction)end.displayTime=packet->content_time;
                        if(packet->delivery)observed_display=prediction_qpc(prediction).value_or(0);
                    }
                    if(!prediction.shouldRender){end.layerCount=0;end.layers=nullptr;}
                    if(diagnostic)options.trace(22,packet->sequence,packet->info.layerCount,
                        std::int64_t(end.layerCount)|(std::int64_t(prediction.shouldRender)<<32));
                    // Optional logger work belongs in the early window, not
                    // after every deadline where it would accumulate drift.
                    if(options.trace)options.trace(3,packet->sequence,end.displayTime,prediction.predictedDisplayTime);
                    // Preserve V579's 2us quantization/function-call guard.
                    // A late preparation still delivers once, then holds its
                    // exact overrun; there is no catch-up or extra frame wait.
                    // Include the edge guard in this final spin window. A
                    // second tiny timer wait for that2us tail would reintroduce
                    // scheduler jitter instead of preserving the early wakeup.
                    const auto source_sleep_started=clock_ns();
                    if((directed || packet->adaptive_buffer || phased || packet->aer_optical_handoff) && !sleep_until(deadline+2'000,packet->adaptive_buffer?1'252'000:PrivateOutputSchedule::preparation_lead+2'000)) {
                        retire(packet);fifo->retire();break;
                    }
                    packet->spare_ns+=clock_ns()-source_sleep_started;
                    const auto at_end=clock_ns();
                    if(packet->batch_credit)if(auto observer=output_started.load())(*observer)(at_end);
                    result=options.real.end(options.real.session,&end);begun=false;
                    const auto returned=clock_ns();
                    if(witnessed_gate)rife_gate_at=witnessed_gate;
                    observe_capture(*packet,end,result,at_end,returned);
                    if(packet->adaptive_buffer && result==XR_SUCCESS && end.layerCount) {
                        if(!directed)framework_clock.submitted(point(deadline-framework_shift),std::chrono::nanoseconds(physical),point(returned-framework_shift));
                        auto late=std::max(std::int64_t{},returned-deadline);
                        // Director may already have rounded a slightly late
                        // preparation/native Begin to the NEXT physical slot.
                        // Measuring only lateness against that new slot hides
                        // the jitter we need to absorb. Retain the sub-slot
                        // readiness deficit against the previous target + P.
                        // Do not train on our own deliberate refill.
                        if(directed && last_buffer_target && !buffer_refilled)
                            late=std::max(late,std::max(packet->prepared_at,
                                begun_at+PrivateRuntimeBudget::presentation_margin)-(last_buffer_target+physical));
                        const auto added=buffer.observe(returned,returned-late);
                        last_buffer_target=deadline;
                        if(diagnostic && added)options.trace(29,packet->sequence,buffer.reserve(),added);
                    }
                    if(XR_FAILED(result) && (packet->pair_previous || packet->content_time) && end.displayTime!=prediction.predictedDisplayTime &&
                        result!=XR_ERROR_SESSION_LOST && result!=XR_ERROR_INSTANCE_LOST) {
                        // The runtime refused the time this frame was made for. The
                        // failed End already closed the frame (ending it again is a
                        // call-order error, which stopped the session in r23): drop
                        // this one frame and carry on with the next.
                        if(options.trace)options.trace(43,packet->sequence,static_cast<std::int64_t>(result),0);
                        result=XR_SUCCESS;
                    } else if(XR_SUCCEEDED(result)) {
                        last_end_display.store(end.displayTime);
                    }
                    last_end_prediction=prediction.predictedDisplayTime;
                    // Optional receipt only after native End: no observer lock,
                    // callback or clock query is added to the handoff edge.
                    if(packet->delivery)packet->delivery->completed(result==XR_SUCCESS && end.layerCount!=0,
                        at_end,returned,observed_display,packet->prepared_at);
                    if(options.accepted_output && result==XR_SUCCESS && end.layerCount)options.accepted_output(returned);
                    if(!options.independent_pacing && std::exchange(packet->batch_credit,false))notify_output_retired(at_end,
                        packet->copy_ns+release_leave-release_enter,packet->first_output_target,packet->spare_ns);
                    last_handoff=at_end;
                    // This consumer exclusively owns the schedule. Commit its
                    // saved edge after the call too, leaving no bookkeeping
                    // between the timestamp and native entry. The completed
                    // wait already guarantees eligibility on monotonic QPC.
                    if(directed && !(slots.valid()?slots.delivered(at_end):schedule.delivered(at_end)))result=XR_ERROR_RUNTIME_FAILURE;
                    if(options.trace)options.trace(8,packet->sequence,at_end,0);
                    // 42: a frame submitted for a content time (UEVR OSR), logged
                    // after its End. Logged before every End, it delayed each native
                    // End and left Luke Ross's menus on a queue one frame shallower,
                    // which staggered (Cyberpunk 2077, 2026-11-03). b = display time,
                    // c = 1 previous frame's slot | 2 content time | 4 content time
                    // other than the prediction.
                    if(options.trace && (packet->pair_previous || packet->content_time))options.trace(42,packet->sequence,end.displayTime,
                        (packet->pair_previous?1:0)|(packet->content_time?2:0)|(packet->content_time && packet->content_time!=prediction.predictedDisplayTime?4:0));
                    if(XR_SUCCEEDED(result))trace(2,packet->sequence,directed?(slots.valid()?slots.delay():schedule.delay()):0);
                    result=drop_refused_frame(packet->sequence,result);
                    if(phased && XR_SUCCEEDED(result) && !post_wait(0))result=XR_ERROR_CALL_ORDER_INVALID;
                }
                // Publish a failed End before freeing a producer credit; a
                // woken producer must not accept another frame in that gap.
                if(XR_FAILED(result))fail(result);
                retire(packet);fifo->retire();
                if(XR_FAILED(result))break;
            }
        } catch(...) {fail(XR_ERROR_RUNTIME_FAILURE);}
        // Provisional sessions can stop after only seeding the virtual clock.
        // Close the real cycle before xrEndSession or a later start.
        if(waited) {XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};begun=XR_SUCCEEDED(options.real.begin(options.real.session,&begin));}
        if(begun) {
            XrFrameEndInfo empty{XR_TYPE_FRAME_END_INFO};empty.environmentBlendMode=XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
            empty.displayTime=display_time(prediction);
            options.real.end(options.real.session,&empty);
        }
        // The next Wait can already be in the runtime while the current End
        // is closed. It is not cancellable by OpenXR; join it, then balance a
        // completed prediction exactly once before session end/restart.
        stopping=true;changed.notify_all();
        if(waiter.joinable())waiter.join();
        std::optional<WaitResult> remaining;
        {std::scoped_lock lock(mutex);remaining=std::move(wait_result);wait_result.reset();wait_job.reset();}
        if(remaining && XR_SUCCEEDED(remaining->result)) {
            XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
            if(XR_SUCCEEDED(options.real.begin(options.real.session,&begin))) {
                XrFrameEndInfo empty{XR_TYPE_FRAME_END_INFO};empty.environmentBlendMode=XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
                empty.displayTime=display_time(remaining->prediction);options.real.end(options.real.session,&empty);
            }
        }
    }
};

struct PrivateOpenXrRuntime::EndFrameReservation {
    std::shared_ptr<Impl> owner;
    Impl::EndTiming independent_end;
    std::unique_lock<std::mutex> acceptance;
    DWORD thread{GetCurrentThreadId()};
    bool reserved{},counted{};
    explicit EndFrameReservation(std::shared_ptr<Impl> state)
        :owner(std::move(state)),acceptance(owner->accept_mutex){}
    void cancel() {
        if(counted) {std::scoped_lock lock(owner->mutex);--owner->outstanding_reservations;counted=false;}
        if(reserved) {owner->fifo->cancel();reserved=false;}
        if(acceptance.owns_lock())acceptance.unlock();
        owner->changed.notify_all();
    }
    void accepted() {
        // Only accepted packets enter the virtual prediction's pending count.
        // Admission itself must not add a refresh to the producer clock.
        if(counted) {std::scoped_lock lock(owner->mutex);--owner->outstanding_reservations;counted=false;}
        reserved=false;
        acceptance.unlock();
        owner->changed.notify_all();
    }
    ~EndFrameReservation(){cancel();}
};

PrivateOpenXrRuntime::PrivateOpenXrRuntime(Options options):impl_(std::make_shared<Impl>(std::move(options))){}
PrivateOpenXrRuntime::~PrivateOpenXrRuntime(){stop();}
int PrivateOpenXrRuntime::initialize_step() const noexcept {return impl_->initialize_step;}
HRESULT PrivateOpenXrRuntime::initialize() {
    auto& s=*impl_;auto& real=s.options.real;
    s.initialize_step=1;
    if(!real.wait || !real.begin || !real.end || !real.create || !real.destroy || !real.enumerate || !real.acquire || !real.wait_image || !real.release || !s.fence_event || !s.options.capacity)return E_INVALIDARG;
    if(s.options.independent_pacing && (!s.independent_ready || !s.timer || !s.copy_completion_event || !s.clean_lag_event))return E_OUTOFMEMORY;
    HRESULT result=S_OK;
    if(s.options.device12 && s.options.queue12) {
        s.device12=s.options.device12;s.queue12=s.options.queue12;
        s.producer_queue12=s.options.producer_queue12?s.options.producer_queue12:s.options.queue12;
        s.fg_copy_queue12=s.options.fg_copy_queue12;
        s.initialize_step=2;result=s.device12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&s.ready12));
        if(SUCCEEDED(result)){s.initialize_step=3;result=s.device12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&s.copy12));}
        const bool cross_queue=(s.options.independent_pacing && s.producer_queue12.Get()!=s.queue12.Get()) ||
                               (s.fg_copy_queue12 && s.fg_copy_queue12.Get()!=s.queue12.Get());
        if(SUCCEEDED(result) && cross_queue) {
            s.initialize_step=9;
            result=s.device12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&s.acquired12));
        }
        if(SUCCEEDED(result)){s.initialize_step=4;result=s.device12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&s.allocator));}
        if(SUCCEEDED(result)){s.initialize_step=5;result=s.device12->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,s.allocator.Get(),nullptr,IID_PPV_ARGS(&s.list));}
        if(SUCCEEDED(result)){s.initialize_step=6;result=s.list->Close();}
        if(SUCCEEDED(result) && s.pipelined_copy()) {
            s.copy_banks[0].allocator=s.allocator;s.copy_banks[0].list=s.list;
            auto& bank=s.copy_banks[1];
            result=s.device12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&bank.allocator));
            if(SUCCEEDED(result))result=s.device12->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,bank.allocator.Get(),nullptr,IID_PPV_ARGS(&bank.list));
            if(SUCCEEDED(result))result=bank.list->Close();
        }
        if(SUCCEEDED(result))s.initialize_step=7;
    } else if(s.options.device11 && s.options.context11) {
        s.initialize_step=8;
        result=s.options.device11->QueryInterface(IID_PPV_ARGS(&s.device11));
        if(SUCCEEDED(result))result=s.options.context11->QueryInterface(IID_PPV_ARGS(&s.context11));
        if(bool(s.options.delivery_device11)!=bool(s.options.delivery_context11))return E_INVALIDARG;
        auto* delivery_device=s.options.delivery_device11?s.options.delivery_device11:s.options.device11;
        auto* delivery_context=s.options.delivery_context11?s.options.delivery_context11:s.options.context11;
        if(SUCCEEDED(result))result=delivery_device->QueryInterface(IID_PPV_ARGS(&s.delivery_device11));
        if(SUCCEEDED(result))result=delivery_context->QueryInterface(IID_PPV_ARGS(&s.delivery_context11));
        ComPtr<ID3D11Multithread> protection;
        if(SUCCEEDED(result))result=s.context11.As(&protection);
        if(SUCCEEDED(result))protection->SetMultithreadProtected(TRUE);
        if(SUCCEEDED(result))result=s.delivery_context11.As(&protection);
        if(SUCCEEDED(result))protection->SetMultithreadProtected(TRUE);
        if(SUCCEEDED(result))result=s.device11->CreateFence(0,D3D11_FENCE_FLAG_NONE,IID_PPV_ARGS(&s.ready11));
        if(SUCCEEDED(result))result=s.delivery_device11->CreateFence(0,D3D11_FENCE_FLAG_NONE,IID_PPV_ARGS(&s.copy11));
    } else result=E_INVALIDARG;
    return result;
}
XrResult PrivateOpenXrRuntime::start() {
    auto& s=*impl_;std::scoped_lock lock(s.mutex);
    if(s.running)return XR_ERROR_SESSION_RUNNING;
    s.fifo=std::make_unique<PrivateOutputFifo<std::shared_ptr<Impl::Packet>>>(s.options.capacity);
    s.prepared.clear();s.binding_write=0;s.wait_job.reset();s.wait_result.reset();s.wait_active=false;s.accepted_packets=s.content_wait_jobs=0;
    if(!s.options.independent_pacing)s.optical_wait_ordinals.clear();
    s.independent_misses.clear();s.independent_preparing.reset();
    s.copying.clear();s.preparer_done=false;s.copy_completion_active=false;s.d11_deferred_publications=0;
    for(auto& bank:s.copy_banks)bank.busy=false;
    s.independent_delivered_count=0;s.independent_idle_count=0;s.independent_starved_count=0;s.independent_severe_starved_count=0;s.independent_ready_residence=0;
    s.independent_runtime_half_rate=false;
    s.independent_pair_head={};s.next_independent_end={};
    s.refresh_wait_policy=PrivateRefreshWaitPolicy{};s.independent_period=0;s.independent_reserve=0;s.independent_expired_count=0;s.independent_cycle_at=0;
    s.independent_interrupted_before=0;s.independent_reserve_limit=0;
    s.last_independent_source_sequence=0;s.newest_independent_batch_id=0;
    s.clean_last_ready=0;s.clean_prev_ready=0;s.last_copy_queue=nullptr;
    s.independent_clean_subcap_until_ns.store(0,std::memory_order_release);
    s.independent_passthrough_subcap_until_ns.store(0,std::memory_order_release);
    s.failure=XR_SUCCESS;s.stopping=false;s.seeded=false;s.independent_frame_requested=false;s.destroying_session=false;s.running=true;s.waits=s.begun=0;s.virtual_time=0;
    if(!s.options.independent_pacing && (!s.options.native_frame_contract || s.options.native_adaptive_wait_lookahead || s.options.native_director_only))s.waiter=std::thread([&s]{s.wait_loop();});
    if(s.pipelined_copy() || s.options.pipeline_d11_pair_copies)
        s.copy_completer=std::thread([&s]{s.complete_copies();});
    s.preparer=std::thread([&s]{s.prepare();});
    s.consumer=std::thread([&s]{s.run();});return XR_SUCCESS;
}
void PrivateOpenXrRuntime::stop(bool destroying) {
    auto& s=*impl_;
    std::scoped_lock serial_stop(s.stop_mutex);
    {std::scoped_lock lock(s.mutex);++s.stop_epoch;s.destroying_session=destroying;s.stopping=true;if(s.fifo)s.fifo->stop();}
    s.independent_clean_subcap_until_ns.store(0,std::memory_order_release);
    s.independent_passthrough_subcap_until_ns.store(0,std::memory_order_release);
    s.changed.notify_all();SetEvent(s.independent_ready);if(s.clean_lag_event)SetEvent(s.clean_lag_event);if(s.consumer.joinable())s.consumer.join();if(s.preparer.joinable())s.preparer.join();if(s.copy_completer.joinable())s.copy_completer.join();
    std::scoped_lock accept(s.accept_mutex);
    // An interrupted GPU wait never authorizes reuse/free. Drain submitted
    // reads before dropping the pending packet leases and command allocator.
    if(s.copy_serial) {if(s.d12())s.await(s.copy12.Get(),s.copy_serial,false);else s.await(s.copy11.Get(),s.copy_serial,false);}
    if(s.ready_serial) {if(s.d12())s.await(s.ready12.Get(),s.ready_serial,false);else s.await(s.ready11.Get(),s.ready_serial,false);}
    // A stopped ready packet may own a successfully waited real target which
    // was intentionally never released. Finish ownership after GPU reads drain,
    // before a session restart or swapchain destruction can reuse that image.
    std::vector<std::shared_ptr<Impl::Chain>> owned_chains;
    {std::scoped_lock lock(s.mutex);owned_chains.reserve(s.chains.size());
     for(auto& [h,c]:s.chains) {auto owner=c->publication?c->publication:c;
         if(std::find(owned_chains.begin(),owned_chains.end(),owner)==owned_chains.end())owned_chains.push_back(owner);}}
    for(auto& c:owned_chains)if(auto target=c->pending_target;target && target->acquired && !target->released) {
        if(!target->waited) {
            XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};wait.timeout=XR_INFINITE_DURATION;
            target->waited=XR_SUCCEEDED(s.options.real.wait_image(c->handle,&wait));
        }
        if(target->waited) {
            XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
            target->released=XR_SUCCEEDED(s.options.real.release(c->handle,&release));
        }
    }
    {std::scoped_lock lock(s.mutex);s.fifo.reset();s.prepared.clear();s.pending=s.outstanding_reservations=0;s.running=false;
     for(auto& [h,c]:s.chains) {c->consumers=0;for(auto& image:c->images)image.readers=0;}
     for(auto& c:owned_chains) {
         // Static runtime images can be acquired/released only once for their
         // entire lifetime, including a session stop/start with retained chains.
         if(c->latest_target && (c->info.createFlags&XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT) &&
             c->latest_target->ready_for_release && c->latest_target->released)c->latest_target->users=0;
         else c->latest_target.reset();
         c->pending_target.reset();c->retained_targets.clear();}}
    // FIFO stop discards packets that never reached the consumer's retire().
    // All workers and acceptance transactions have joined, so return exactly
    // those remaining source credits without claiming a native submission.
    if(!s.options.independent_pacing) {
        const auto cancelled=s.source_credits.exchange(0);
        if(auto observer=s.output_retired.load())for(unsigned i=0;i<cancelled;++i)(*observer)(0,0,0,0);
    }
    s.changed.notify_all();
}
XrResult PrivateOpenXrRuntime::drain() {
    auto& s=*impl_;std::unique_lock lock(s.mutex);
    s.changed.wait(lock,[&]{return s.stopping || (!s.pending && !s.outstanding_reservations &&
        (s.d12() || (!s.copy_completion_active && s.copying.empty())) &&
        std::none_of(s.copy_banks.begin(),s.copy_banks.end(),[](const auto& bank){return bank.busy;}));});
    return s.failure;
}
void PrivateOpenXrRuntime::set_ready_clock(bool enabled) noexcept {
    auto& s=*impl_;
    {std::scoped_lock lock(s.mutex);
     enabled=enabled && s.options.native_frame_contract;
     if(s.ready_clock.exchange(enabled)==enabled)return;
     s.refresh_wait_policy=PrivateRefreshWaitPolicy{};}
    s.changed.notify_all();
    try{s.trace(41,enabled?1:0);}catch(...){}
}
void PrivateOpenXrRuntime::set_rife_handoff(bool enabled) noexcept {
    impl_->rife_handoff=enabled && impl_->options.native_frame_contract;
}
void PrivateOpenXrRuntime::set_aer_optical_handoff(bool enabled) noexcept {
    impl_->aer_optical_handoff=enabled && impl_->options.native_frame_contract && impl_->options.native_director_only;
}
bool PrivateOpenXrRuntime::ready_clock_enabled() const noexcept {return impl_->ready_clock.load();}
XrResult PrivateOpenXrRuntime::set_director_enabled(bool enabled) {
    auto& s=*impl_;if(s.options.independent_pacing)return XR_SUCCESS;
    std::scoped_lock accept(s.accept_mutex);
    std::unique_lock lock(s.mutex);
    if(s.director_enabled.load()==enabled)return s.failure;
    const bool shared_native_transport=s.options.native_frame_contract && !s.options.native_director_only;
    if(!shared_native_transport)s.changed.wait(lock,[&]{return s.stopping || !s.pending;});
    if(XR_FAILED(s.failure))return s.failure;
    const auto capacity=s.delivery_capacity(s.requested_capacity,enabled);
    if(s.fifo && !s.fifo->set_capacity(capacity))return XR_ERROR_RUNTIME_FAILURE;
    s.options.capacity=capacity;s.stable_phase=capacity>=3;
    s.director_enabled=enabled;++s.policy_epoch;
    if(s.options.native_director_only)s.refresh_wait_policy=PrivateRefreshWaitPolicy{};
    // Keep any already-owned native Wait; only remove a future CPU deadline.
    if(s.wait_job)s.wait_job->target=0;
    lock.unlock();s.changed.notify_all();return XR_SUCCESS;
}
bool PrivateOpenXrRuntime::director_enabled() const noexcept {
    return impl_->director_enabled.load(std::memory_order_relaxed);
}
void PrivateOpenXrRuntime::finish_generation_initialization() noexcept {
    if(!impl_->options.independent_pacing)return;
    const auto finished=clock_ns();
    impl_->generation_initialized_at=finished;
    if(impl_->tracing())impl_->options.trace(103,0,finished,0);
}
void PrivateOpenXrRuntime::tag_next_end_for_source_batch(bool tracked,std::int64_t target) noexcept {
    if(impl_->options.independent_pacing)return;
    impl_->next_batch_credit=tracked;impl_->next_batch_target=target;
}
void PrivateOpenXrRuntime::set_output_start_observer(std::function<void(std::int64_t)> observer) {
    if(impl_->options.independent_pacing)return;
    impl_->output_started.store(observer?std::make_shared<std::function<void(std::int64_t)>>(std::move(observer)):nullptr);
}
void PrivateOpenXrRuntime::set_output_retirement_observer(std::function<void(std::int64_t,std::int64_t,std::int64_t,std::int64_t)> observer) {
    if(impl_->options.independent_pacing)return;
    impl_->output_retired.store(observer?std::make_shared<Impl::RetirementObserver>(std::move(observer)):nullptr);
}
void PrivateOpenXrRuntime::set_clean_bypass(bool enabled) {
    auto& s=*impl_;
    if(s.clean_bypass.load()==enabled)return;
    std::scoped_lock accept(s.accept_mutex);
    {std::scoped_lock lock(s.mutex);
     if(s.clean_bypass.exchange(enabled)==enabled)return;
     ++s.policy_epoch;
     s.independent_clean_subcap_until_ns.store(0,std::memory_order_release);
     s.clean_last_ready=0;s.clean_prev_ready=0;
     s.refresh_wait_policy=PrivateRefreshWaitPolicy{};
     if(enabled && s.wait_job)s.wait_job->target=0;}
    if(s.clean_lag_event)SetEvent(s.clean_lag_event);
    s.changed.notify_all();
}
bool PrivateOpenXrRuntime::clean_bypass_enabled() const noexcept {return impl_->clean_bypass.load();}
void PrivateOpenXrRuntime::set_passthrough_admission(bool enabled) {
    auto& s=*impl_;
    if(s.passthrough_admission.load()==enabled)return;
    {std::scoped_lock lock(s.mutex);
     if(s.passthrough_admission.exchange(enabled)==enabled)return;
     s.independent_passthrough_subcap_until_ns.store(0,std::memory_order_release);}
    s.changed.notify_all();
}
bool PrivateOpenXrRuntime::passthrough_admission_enabled() const noexcept {
    return impl_->passthrough_admission.load();
}
XrResult PrivateOpenXrRuntime::set_buffer_capacity(std::size_t capacity,bool stabilization_active,bool reset_learning) {
    if(impl_->options.independent_pacing)return XR_SUCCESS;
    if(capacity!=2 && capacity!=3)return XR_ERROR_VALIDATION_FAILURE;
    auto& s=*impl_;std::scoped_lock accept(s.accept_mutex);
    std::unique_lock lock(s.mutex);
    const bool buffered=s.options.adaptive_buffer && stabilization_active && capacity==3;
    const auto requested=capacity;capacity=s.delivery_capacity(requested,s.director_enabled.load());
    const bool active_changed=s.options.native_frame_contract &&
        (!s.options.native_director_only || s.director_enabled.load()) && s.stabilization_active!=stabilization_active;
    reset_learning=reset_learning && (s.buffered.load() || buffered);
    if(s.options.capacity==capacity && s.requested_capacity==requested && s.buffered.load()==buffered && !reset_learning && !active_changed)return s.failure;
    if(!s.running) {
        if(XR_FAILED(s.failure))return s.failure;
        s.stabilization_active=stabilization_active;
        if(active_changed)s.refresh_wait_policy=PrivateRefreshWaitPolicy{};
        s.requested_capacity=requested;s.options.capacity=capacity;s.stable_phase=capacity>=3;s.buffered=buffered;++s.policy_epoch;return XR_SUCCESS;
    }
    // Let the ordinary consumer finish every accepted image. Keep the FIFO
    // object and all GPU resources; only reset future admission and learning.
    // The shared native consumer has no separate Director/Framework phase to
    // drain. Change only FUTURE admission; owned packets keep their images and
    // credits. Shrinking below current occupancy naturally blocks new reserve.
    const bool shared_native_transport=s.options.native_frame_contract && !s.options.native_director_only;
    if(!shared_native_transport)s.changed.wait(lock,[&]{return s.stopping || !s.pending;});
    if(XR_FAILED(s.failure))return s.failure;
    if(s.stopping)return XR_ERROR_SESSION_NOT_RUNNING;
    if(!s.fifo || !s.fifo->set_capacity(capacity))return XR_ERROR_RUNTIME_FAILURE;
    s.stabilization_active=stabilization_active;
    if(active_changed)s.refresh_wait_policy=PrivateRefreshWaitPolicy{};
    s.requested_capacity=requested;s.options.capacity=capacity;s.stable_phase=capacity>=3;s.buffered=buffered;++s.policy_epoch;
    if(s.wait_job)s.wait_job->target=0;
    lock.unlock();s.changed.notify_all();return XR_SUCCESS;
}
std::size_t PrivateOpenXrRuntime::buffer_capacity() const noexcept {
    std::scoped_lock lock(impl_->mutex);return impl_->options.capacity;
}
PrivateOpenXrRuntime::IndependentLoad PrivateOpenXrRuntime::independent_load() const {
    auto& s=*impl_;std::scoped_lock lock(s.mutex);
    const auto cap=s.options.independent_buffer?std::min(kIndependentMaximumReserveFrames,s.options.independent_buffer()):kIndependentMaximumReserveFrames;
    // Status is read before the first native Wait too. It must not turn an
    // unseeded period of zero into a sticky 2ms minimum for the whole session.
    const auto observed=s.independent_period.load();
    const auto physical=observed>0?observed:11'111'111;
    return {s.pending,std::min(s.independent_reserve.load(),physical*cap),physical,s.independent_expired_count.load(),s.independent_cycle_at.load(),
        s.prepared.size(),s.independent_ready_residence.load(),s.independent_delivered_count.load(),s.independent_idle_count.load(),s.independent_pair_head,
        s.independent_starved_count.load(),s.independent_runtime_half_rate.load(std::memory_order_relaxed),s.independent_severe_starved_count.load()};
}
std::int64_t PrivateOpenXrRuntime::consume_wait_boundary_slew_ns() noexcept {
    return impl_->independent_wait_slew_ns.exchange(0,std::memory_order_acq_rel);
}
XrResult PrivateOpenXrRuntime::wait_frame(const XrFrameWaitInfo* info,XrFrameState* output) {
    if(!valid(info,XR_TYPE_FRAME_WAIT_INFO) || !output || output->type!=XR_TYPE_FRAME_STATE || output->next)return XR_ERROR_VALIDATION_FAILURE;
    const auto admitted=wait_for_clean_admission();if(XR_FAILED(admitted))return admitted;
    auto result=predict_frame(output);if(XR_FAILED(result))return result;
    std::scoped_lock lock(impl_->mutex);++impl_->waits;return result;
}
XrResult PrivateOpenXrRuntime::wait_for_clean_admission() {
    // With no image effects, apply backpressure before the next game render,
    // rather than letting virtual Wait run ahead until End fills the FIFO.
    // At headset cap, hold pending==0 to avoid adding a VSync of latency;
    // when Independent native delivery is starved/idle below cap, remove the
    // CPU queue cap (mailbox superseding keeps output fresh) and bound D3D12
    // GPU lag to one frame in flight via ready12 (clean_prev_ready).
    // An accepted packet keeps its native owner and is never cancelled here.
    std::uint64_t lag_gate{};
    {
        auto& s=*impl_;std::unique_lock lock(s.mutex);
        s.changed.wait(lock,[&]{
            if(s.stopping || XR_FAILED(s.failure) || !s.running)return true;
            if(s.clean_bypass.load()) {
                const std::size_t limit = s.clean_subcap_active(clock_ns())
                    ? std::numeric_limits<std::size_t>::max() : std::size_t{1};
                return s.pending < limit;
            }
            if(s.options.independent_pacing && s.passthrough_admission.load()) {
                const std::size_t limit = s.passthrough_subcap_active(clock_ns())
                    ? std::size_t{2} : std::size_t{1};
                return s.pending < limit;
            }
            return true;
        });
        if(XR_FAILED(s.failure))return s.failure;
        if(!s.running || s.stopping)return XR_ERROR_SESSION_NOT_RUNNING;
        if(s.options.independent_pacing && s.d12() && s.clean_bypass.load())
            lag_gate=s.clean_prev_ready;
    }
    if(lag_gate) {
        auto& s=*impl_;
        if(s.ready12 && s.clean_lag_event) {
            const auto completed=s.ready12->GetCompletedValue();
            if(completed!=UINT64_MAX && completed<lag_gate) {
                const auto wait_started=s.tracing()?clock_ns():0;
                ResetEvent(s.clean_lag_event);
                if(SUCCEEDED(s.ready12->SetEventOnCompletion(lag_gate,s.clean_lag_event))) {
                    while(!s.stopping && s.clean_bypass.load(std::memory_order_acquire)) {
                        const auto now_completed=s.ready12->GetCompletedValue();
                        if(now_completed==UINT64_MAX || now_completed>=lag_gate)break;
                        WaitForSingleObject(s.clean_lag_event,50);
                    }
                }
                if(wait_started)s.options.trace(111,lag_gate,wait_started,clock_ns());
            }
            std::scoped_lock lock(s.mutex);
            if(XR_FAILED(s.failure))return s.failure;
            if(!s.running || s.stopping)return XR_ERROR_SESSION_NOT_RUNNING;
        }
    }
    return XR_SUCCESS;
}
XrResult PrivateOpenXrRuntime::predict_frame(XrFrameState* output) {
    if(!output || output->type!=XR_TYPE_FRAME_STATE || output->next)return XR_ERROR_VALIDATION_FAILURE;
    auto& s=*impl_;std::unique_lock lock(s.mutex);
    if(!s.running)return XR_ERROR_SESSION_NOT_RUNNING;
    // OpenComposite begins a temporary D3D11 session, then replaces it with
    // Vulkan without ever requesting a frame. Driving that unused session
    // makes VDXR time out and leaves old STOPPING events for the replacement.
    // Seed only on application frame demand, not xrBeginSession. The waiter
    // still wakes on stop, so unused sessions need no native frame cleanup.
    if(s.options.independent_pacing && !s.stopping && !s.independent_frame_requested) {
        s.independent_frame_requested=true;s.changed.notify_all();
    }
    s.changed.wait(lock,[&]{return s.stopping || s.seeded;});
    if(XR_FAILED(s.failure))return s.failure;if(s.stopping)return XR_ERROR_SESSION_NOT_RUNNING;
    const auto interval=s.period(s.anchor.predictedDisplayPeriod);
    auto target=s.options.independent_pacing
        ? clock_ns()+s.anchor_offset
        : s.anchor.predictedDisplayTime+std::max<std::int64_t>(0,clock_ns()-s.anchor_at)+static_cast<XrDuration>(s.pending)*interval;
    target=std::max(target,s.virtual_time+1);s.virtual_time=target;
    output->predictedDisplayTime=target;output->predictedDisplayPeriod=interval;output->shouldRender=s.anchor.shouldRender;return XR_SUCCESS;
}
XrResult PrivateOpenXrRuntime::begin_frame(const XrFrameBeginInfo* info) {
    if(!valid(info,XR_TYPE_FRAME_BEGIN_INFO))return XR_ERROR_VALIDATION_FAILURE;
    auto& s=*impl_;std::scoped_lock lock(s.mutex);
    if(XR_FAILED(s.failure))return s.failure;if(!s.running || s.stopping)return XR_ERROR_SESSION_NOT_RUNNING;
    if(!s.waits){s.refused_end(5,GetCurrentThreadId(),s.begun);return XR_ERROR_CALL_ORDER_INVALID;}--s.waits;
    const auto result=s.begun?XR_FRAME_DISCARDED:XR_SUCCESS;s.begun=1;return result;
}
void PrivateOpenXrRuntime::pair_next_end_with_previous() noexcept {impl_->pair_next.store(true);}
XrResult PrivateOpenXrRuntime::discard_virtual_frame() {
    auto& s=*impl_;std::scoped_lock accept(s.accept_mutex);
    {std::scoped_lock lock(s.mutex);
     if(XR_FAILED(s.failure))return s.failure;
     if(!s.running || s.stopping)return XR_ERROR_SESSION_NOT_RUNNING;
     if(!s.begun)return XR_ERROR_CALL_ORDER_INVALID;
     s.begun=0;s.pair_next=false;s.next_content_time=0;s.next_independent_end={};}
    s.changed.notify_all();return XR_SUCCESS;
}
XrTime PrivateOpenXrRuntime::last_native_display_time() const noexcept {
    return impl_->options.independent_pacing?impl_->last_end_prediction.load():impl_->last_end_display.load();
}
PrivateOpenXrRuntime::NativeSlotAnchor PrivateOpenXrRuntime::native_slot_anchor() const noexcept {
    std::scoped_lock lock(impl_->mutex);
    const XrTime delivered=impl_->last_end_display.load();
    const XrTime cycle=impl_->options.independent_pacing
        ? std::max(impl_->last_end_prediction.load(),impl_->last_native_cycle_prediction.load())
        : delivered;
    return {cycle, delivered, impl_->pending};
}
void PrivateOpenXrRuntime::set_next_end_content_time(XrTime time) noexcept {impl_->next_content_time.store(time);}
void PrivateOpenXrRuntime::set_next_independent_deadline(std::int64_t due,bool phase_head,
    IndependentRecoveryTiming recovery,IndependentD3D11Copy d11_copy,
    std::uint64_t source_sequence) noexcept {
    std::scoped_lock lock(impl_->mutex);
    impl_->next_independent_end={due,phase_head,GetCurrentThreadId(),due>0?recovery:IndependentRecoveryTiming{},d11_copy,due>0?source_sequence:0ULL};
}
XrResult PrivateOpenXrRuntime::end_frame(const XrFrameEndInfo* info,const std::shared_ptr<InterfaceDeliveryReceipt>& delivery) {
    if(!info || info->type!=XR_TYPE_FRAME_END_INFO)return XR_ERROR_VALIDATION_FAILURE;
    std::shared_ptr<EndFrameReservation> reservation;
    const auto admitted=reserve_end_frame(reservation);
    return XR_FAILED(admitted)?admitted:end_frame_reserved(info,delivery,reservation);
}
XrResult PrivateOpenXrRuntime::reserve_end_frame(std::shared_ptr<EndFrameReservation>& output) {
    output.reset();
    auto reservation=std::make_shared<EndFrameReservation>(impl_);
    auto& s=*impl_;
    {std::scoped_lock lock(s.mutex);
     if(s.options.independent_pacing && s.next_independent_end.thread==reservation->thread)
         reservation->independent_end=std::exchange(s.next_independent_end,{});
     if(XR_FAILED(s.failure))return s.failure;if(!s.running || s.stopping)return XR_ERROR_SESSION_NOT_RUNNING;
     if(!s.begun){s.refused_end(1,GetCurrentThreadId(),s.waits);return XR_ERROR_CALL_ORDER_INVALID;}}
    {std::scoped_lock lock(s.mutex);++s.outstanding_reservations;reservation->counted=true;}
    if(!s.fifo->reserve()){std::scoped_lock lock(s.mutex);return XR_FAILED(s.failure)?s.failure:XR_ERROR_SESSION_NOT_RUNNING;}
    reservation->reserved=true;
    output=std::move(reservation);
    return XR_SUCCESS;
}
XrResult PrivateOpenXrRuntime::end_frame_reserved(const XrFrameEndInfo* info,
    const std::shared_ptr<InterfaceDeliveryReceipt>& delivery,
    const std::shared_ptr<EndFrameReservation>& reservation) {
    if(!reservation || reservation->owner!=impl_ || reservation->thread!=GetCurrentThreadId() ||
        !reservation->reserved || !reservation->acceptance.owns_lock()) {
        impl_->refused_end(2,GetCurrentThreadId(),(!reservation?1:0)|(reservation && reservation->owner!=impl_?2:0)|
            (reservation && reservation->thread!=GetCurrentThreadId()?4:0)|(reservation && !reservation->reserved?8:0)|
            (reservation && !reservation->acceptance.owns_lock()?16:0));
        return XR_ERROR_CALL_ORDER_INVALID;
    }
    struct CancelUnused {const std::shared_ptr<EndFrameReservation>& value;~CancelUnused(){value->cancel();}} cancel{reservation};
    if(!info || info->type!=XR_TYPE_FRAME_END_INFO)return XR_ERROR_VALIDATION_FAILURE;
    auto& s=*impl_;
    {std::scoped_lock lock(s.mutex);if(XR_FAILED(s.failure))return s.failure;if(!s.running || s.stopping)return XR_ERROR_SESSION_NOT_RUNNING;
     if(!s.begun){s.refused_end(3,GetCurrentThreadId(),s.waits);return XR_ERROR_CALL_ORDER_INVALID;}}
    std::shared_ptr<Impl::Packet> packet;
    struct Reservation {
        Impl& s;std::shared_ptr<Impl::Packet>& packet;bool accepted{},counted{};
        ~Reservation(){if(accepted)return;{std::scoped_lock lock(s.mutex);
            if(counted)--s.pending;
            if(packet)for(auto& lease:packet->leases) {
                if(!lease.source_released)--lease.chain->images[lease.image].readers;
                --lease.chain->consumers;
            }}
            if(!s.options.independent_pacing && packet && std::exchange(packet->batch_credit,false))s.notify_output_retired(0);
            s.changed.notify_all();}
    } transaction{s,packet};
    packet=std::make_shared<Impl::Packet>();packet->delivery=delivery;
    packet->independent_due=reservation->independent_end.due;
    packet->phase_head=reservation->independent_end.phase_head;
    packet->recovery=reservation->independent_end.recovery;
    packet->clean_bypass=s.clean_bypass.load();
    if(!packet->clean_bypass)packet->d11_copy=reservation->independent_end.d11_copy;
    packet->director=!packet->clean_bypass && s.director_enabled.load();
    packet->rife_handoff=!packet->clean_bypass && s.rife_handoff.load();
    packet->aer_optical_handoff=!packet->clean_bypass && s.aer_optical_handoff.load();
    packet->adaptive_buffer=!packet->clean_bypass && s.buffered.load();packet->policy_epoch=s.policy_epoch;XrResult result;
    if(!s.options.independent_pacing) {
        packet->batch_credit=s.next_batch_credit.exchange(false);
        packet->first_output_target=s.next_batch_target.exchange(0);
        if(packet->batch_credit)++s.source_credits;
    }
    const auto paired=s.pair_next.exchange(false);const auto content=s.next_content_time.exchange(0);
    packet->pair_previous=!packet->clean_bypass && paired;
    packet->content_time=packet->clean_bypass?0:content;
    {std::scoped_lock lock(s.mutex);result=s.own(*packet,*info);
     if(XR_FAILED(result)){if(result==XR_ERROR_CALL_ORDER_INVALID)s.refused_end(4,s.refused_lease,s.refused_lease_state);return result;}
     packet->sequence=++s.sequence;
     if(s.d12()? !s.options.independent_pacing : !s.options.d11_release_readiness)packet->ready=s.ready_serial+1;}
    if(s.d12()? !s.options.independent_pacing : !s.options.d11_release_readiness) {
        const auto ready=s.d12()?s.producer_queue12->Signal(s.ready12.Get(),packet->ready):s.context11->Signal(s.ready11.Get(),packet->ready);
        if(!s.d12())s.context11->Flush();
        if(FAILED(ready)) {s.fail(XR_ERROR_RUNTIME_FAILURE,"end_frame_ready_signal");return XR_ERROR_RUNTIME_FAILURE;}
        s.ready_serial=packet->ready;
    }
    packet->accepted_at=clock_ns();
    bool batch_advanced{};
    {std::scoped_lock lock(s.mutex);++s.pending;transaction.counted=true;
     if(s.options.independent_pacing) {
         if(s.d12() && packet->clean_bypass && packet->ready) {
             s.clean_prev_ready=s.clean_last_ready;
             s.clean_last_ready=packet->ready;
         }
         const auto src_seq=reservation->independent_end.source_sequence;
         if(src_seq) {
             if(src_seq!=s.last_independent_source_sequence) {
                 s.last_independent_source_sequence=src_seq;
                 s.newest_independent_batch_id.fetch_add(1,std::memory_order_release);
                 batch_advanced=true;
             }
             packet->batch_id=s.newest_independent_batch_id.load(std::memory_order_relaxed);
         } else if(s.last_independent_source_sequence) {
             s.last_independent_source_sequence=0;
             s.newest_independent_batch_id.fetch_add(1,std::memory_order_release);
             batch_advanced=true;
         }
     }}
    if(batch_advanced)s.changed.notify_all();
    if(!s.fifo->accept(packet))return XR_ERROR_SESSION_NOT_RUNNING;
    transaction.accepted=true;{
        const bool native_policy=s.options.native_adaptive_wait_lookahead &&
            (!s.options.native_director_only || packet->director);
        const auto physical=native_policy && s.options.physical_period?s.options.physical_period():0;
        std::scoped_lock lock(s.mutex);s.begun=0;++s.accepted_packets;
        if(!s.options.independent_pacing)packet->accepted_ordinal=s.accepted_packets;
        if(!s.options.independent_pacing && packet->batch_credit && (!s.options.native_frame_contract ||
           s.options.native_adaptive_wait_lookahead || s.options.native_director_only))
            s.optical_wait_ordinals.emplace(packet->accepted_ordinal,true);
        if(native_policy && s.stabilization_active)
            s.refresh_wait_policy.observe(packet->accepted_at,physical);
    }s.changed.notify_all();
    reservation->accepted();
    s.trace(1,packet->sequence);return XR_SUCCESS;
}
XrResult PrivateOpenXrRuntime::create_swapchain(const XrSwapchainCreateInfo* info,XrSwapchain* output,D3D12_RESOURCE_STATES image_state,std::uint32_t image_count,XrSwapchain publication_source,ID3D12Device* d11_output_owner,unsigned publication_lane,bool shared_simultaneous,bool native_1x1_sink,bool external_backing) {
    return create_swapchain_impl(info,output,image_state,image_count,publication_source,d11_output_owner,publication_lane,false,false,shared_simultaneous,native_1x1_sink,external_backing);
}
XrResult PrivateOpenXrRuntime::create_optional_swapchain(const XrSwapchainCreateInfo* info,XrSwapchain* output) {
    return create_swapchain_impl(info,output,D3D12_RESOURCE_STATE_RENDER_TARGET,3,XR_NULL_HANDLE,nullptr,0,true);
}
XrResult PrivateOpenXrRuntime::create_background_swapchain(const XrSwapchainCreateInfo* info,XrSwapchain* output,
    D3D12_RESOURCE_STATES state,std::uint32_t count,XrSwapchain source,unsigned lane,bool external_backing) {
    return create_swapchain_impl(info,output,state,count,source,nullptr,lane,false,true,false,false,external_backing);
}
XrResult PrivateOpenXrRuntime::create_swapchain_impl(const XrSwapchainCreateInfo* info,XrSwapchain* output,D3D12_RESOURCE_STATES image_state,std::uint32_t image_count,XrSwapchain publication_source,ID3D12Device* d11_output_owner,unsigned publication_lane,bool optional,bool background,bool shared_simultaneous,bool native_1x1_sink,bool external_backing) {
    if(!info || !output || info->type!=XR_TYPE_SWAPCHAIN_CREATE_INFO || image_count<1 || image_count>3)return XR_ERROR_VALIDATION_FAILURE;
    const bool pooled=publication_source!=XR_NULL_HANDLE;
    // A packed stereo image or texture array is still one source domain: its
    // full resource and owned view rectangles/slices travel together. Pooling
    // never joins different sources, and compatibility includes the array size.
    // Unknown extensions, static/protected/depth/cube chains stay independent.
    if(pooled && (info->next || info->createFlags || !info->arraySize || info->faceCount!=1 ||
        !(info->usageFlags&XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) ||
        (info->usageFlags&XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)))return XR_ERROR_VALIDATION_FAILURE;
    auto& s=*impl_;std::unique_lock lock(s.mutex);
    const bool off_map=optional || (background && s.options.independent_pacing && s.d12());
    Impl::OptionalWork optional_work(s,optional);
    const bool was_running=s.running;
    const auto stop_epoch=s.stop_epoch;
    if(off_map)*output=XR_NULL_HANDLE;
    publication_lane=(s.options.independent_pacing && !s.options.share_source_native_sink)?std::min(publication_lane,1U):0;
    const bool app_sink_pool=s.options.share_source_native_sink && !pooled && !optional && !background &&
        !info->next && !info->createFlags && info->arraySize && info->faceCount==1 &&
        (info->usageFlags&XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) &&
        !(info->usageFlags&XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
    auto chain=std::make_shared<Impl::Chain>();chain->info=*info;chain->info.next=nullptr;
    chain->optional_ui=optional && s.options.independent_pacing && (s.d12() || s.options.d11_release_readiness);
    chain->d11_output_owner=d11_output_owner;
    chain->image_state=(info->usageFlags&XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)?D3D12_RESOURCE_STATE_DEPTH_WRITE:image_state;
    if(pooled) {
        std::erase_if(s.publication_pools,[](auto& weak){return weak.expired();});
        for(auto& weak:s.publication_pools)if(auto candidate=weak.lock();candidate && candidate->publication_owners &&
            Impl::compatible(*candidate,*info,chain->image_state,publication_source,publication_lane,s.options.share_source_native_sink)){chain->publication=candidate;break;}
        if(!chain->publication) {
            chain->publication=std::make_shared<Impl::Chain>();chain->publication->info=chain->info;
            chain->publication->image_state=chain->image_state;
            chain->publication->publication_source=publication_source;
            chain->publication->publication_lane=publication_lane;
        }
    } else if(app_sink_pool) {
        chain->publication=std::make_shared<Impl::Chain>();chain->publication->info=chain->info;
        chain->publication->image_state=chain->image_state;
        chain->publication->publication_lane=0;
    }
    auto& endpoint=Impl::destination(*chain);
    const bool created=endpoint.handle==XR_NULL_HANDLE;
    // Pin an existing pool before dropping the mutex. Retirement may remove
    // its last published owner while this new private image is being built.
    const bool reserved_owner=off_map && pooled && !created;
    if(reserved_owner)++endpoint.publication_owners;
    if(off_map)lock.unlock();
    auto abandon=[&](XrResult r) {
        bool destroy=created;
        if(reserved_owner) {
            if(!lock.owns_lock())lock.lock();
            destroy=!--endpoint.publication_owners;
        }
        if(destroy && endpoint.handle) {
            if(lock.owns_lock())lock.unlock();
            s.options.real.destroy(endpoint.handle);
        }
        return r;
    };
    try {
    if(background && off_map && s.tracing())
        s.options.trace(104,xr_handle_bits(publication_source),pooled?1:0,created?1:0);
    const bool want_1x1_depth = native_1x1_sink && !pooled && s.d12() &&
        (info->usageFlags&XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)!=0 &&
        info->faceCount==1 && (info->width>1 || info->height>1 || info->arraySize>1 || info->mipCount>1);
    bool created_1x1_depth=false;
    if(created) {
        XrResult result=XR_ERROR_RUNTIME_FAILURE;
        if(want_1x1_depth) {
            XrSwapchainCreateInfo tiny=*info;
            tiny.width=1;tiny.height=1;tiny.arraySize=1;tiny.mipCount=1;tiny.sampleCount=1;
            result=s.options.real.create(s.options.real.session,&tiny,&endpoint.handle);
            if(XR_SUCCEEDED(result)) {
                created_1x1_depth=true;
                chain->local_only_depth=true;
            }
        }
        if(!created_1x1_depth) {
            result=s.options.real.create(s.options.real.session,info,&endpoint.handle);
        }
        if(XR_FAILED(result)) {
            // The extra lane is an overlap optimization, never a reason to
            // refuse a working runtime's swapchain budget. Existing source/
            // format/state isolation remains mandatory in the shared fallback.
            if(result==XR_ERROR_LIMIT_REACHED && pooled && publication_lane) {
                if(s.tracing())s.options.trace(88,xr_handle_bits(publication_source),publication_lane,result);
                if(lock.owns_lock())lock.unlock();
                return create_swapchain_impl(info,output,image_state,image_count,publication_source,d11_output_owner,0,optional,background);
            }
            return result;
        }
        unsigned count{};result=s.options.real.enumerate(endpoint.handle,0,&count,nullptr);
        if(XR_FAILED(result) || !count)return abandon(XR_FAILED(result)?result:XR_ERROR_RUNTIME_FAILURE);
        if(s.d12()) {
            std::vector<XrSwapchainImageD3D12KHR> images(count,{XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR});
            result=s.options.real.enumerate(endpoint.handle,count,&count,reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));
            if(XR_FAILED(result))return abandon(result);
            for(auto& image:images){if(!image.texture)return abandon(XR_ERROR_RUNTIME_FAILURE);endpoint.real12.emplace_back(image.texture);}
        } else {
            std::vector<XrSwapchainImageD3D11KHR> images(count,{XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
            result=s.options.real.enumerate(endpoint.handle,count,&count,reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data()));
            if(XR_FAILED(result))return abandon(result);
            for(auto& image:images){if(!image.texture)return abandon(XR_ERROR_RUNTIME_FAILURE);endpoint.real11.emplace_back(image.texture);}
        }
    }
    const unsigned private_count=(info->createFlags&XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT)?1:image_count;
    chain->images.resize(private_count);HRESULT made=S_OK;
    if(s.d12()) {
        if(external_backing && pooled) {
            chain->external_backing=true;
            chain->image_state=D3D12_RESOURCE_STATE_COMMON;
        } else {
        auto desc=endpoint.real12.front()->GetDesc();D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
        if(created_1x1_depth) {
            desc.Width=info->width;
            desc.Height=info->height;
            desc.DepthOrArraySize=static_cast<UINT16>(std::max<std::uint32_t>(1,info->arraySize));
            desc.MipLevels=static_cast<UINT16>(std::max<std::uint32_t>(1,info->mipCount));
            desc.SampleDesc.Count=std::max<std::uint32_t>(1,info->sampleCount);
            desc.SampleDesc.Quality=0;
        }
        if(s.options.share_source_native_sink && pooled && !created &&
           info->mipCount && info->mipCount<desc.MipLevels)
            desc.MipLevels=static_cast<UINT16>(info->mipCount);
        bool allocated_shared=false;
        if(shared_simultaneous && !pooled && !created_1x1_depth &&
           desc.SampleDesc.Count==1 && desc.MipLevels==1 &&
           !(info->usageFlags&XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) {
            auto shared_desc=desc;
            shared_desc.Layout=D3D12_TEXTURE_LAYOUT_UNKNOWN;
            shared_desc.Flags|=D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS|D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            if(info->usageFlags&XR_SWAPCHAIN_USAGE_UNORDERED_ACCESS_BIT)
                shared_desc.Flags|=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            HRESULT shared_hr=S_OK;
            for(auto& image:chain->images) {
                shared_hr=s.device12->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_SHARED,&shared_desc,
                    D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&image.d12));
                if(FAILED(shared_hr))break;
                image.d12->SetName(L"OFXR shared private distributor image");
            }
            if(SUCCEEDED(shared_hr)) {
                allocated_shared=true;
                chain->image_state=D3D12_RESOURCE_STATE_COMMON;
            } else {
                for(auto& image:chain->images)image.d12.Reset();
            }
        }
        if(!allocated_shared) {
            for(auto& image:chain->images) {
                made=s.device12->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,chain->image_state,nullptr,IID_PPV_ARGS(&image.d12));if(FAILED(made))break;
                image.d12->SetName(L"OFXR private distributor image");
            }
        }
        }
    } else {
        D3D11_TEXTURE2D_DESC desc{};endpoint.real11.front()->GetDesc(&desc);
        if(s.options.share_source_native_sink && pooled && !created &&
           info->mipCount && info->mipCount<desc.MipLevels) {
            desc.MipLevels=info->mipCount;
            desc.MiscFlags&=~D3D11_RESOURCE_MISC_GENERATE_MIPS;
        }
        const bool is_depth_chain=
            (info->usageFlags&XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)!=0 ||
            (desc.BindFlags&D3D11_BIND_DEPTH_STENCIL)!=0;
        if(s.delivery_device11.Get()!=s.device11.Get()) {
            desc.MiscFlags&=~(D3D11_RESOURCE_MISC_SHARED|D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX);
            desc.MiscFlags|=D3D11_RESOURCE_MISC_SHARED|D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
        }
        const bool share_owned_output=d11_output_owner && !info->next && !info->createFlags &&
            info->faceCount==1 && info->arraySize && info->mipCount==1 && info->sampleCount==1 &&
            (info->usageFlags&XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) &&
            !(info->usageFlags&XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
        for(auto& image:chain->images) {
            unsigned step{};
            made=share_owned_output?owned_d11_output::create(s.device11.Get(),d11_output_owner,desc,&image.d11,&step):E_NOINTERFACE;
            if(d11_output_owner && s.tracing() && (&image==chain->images.data())) {
                s.options.trace(83,xr_handle_bits(publication_source),std::uint32_t(made),
                    (std::int64_t(step)<<32)|desc.MipLevels);
                s.options.trace(84,xr_handle_bits(publication_source),
                    (std::int64_t(desc.BindFlags)<<32)|desc.MiscFlags,(std::int64_t(desc.Usage)<<32)|desc.Format);
                s.options.trace(85,xr_handle_bits(publication_source),
                    (std::int64_t(desc.Width)<<32)|desc.Height,(std::int64_t(info->mipCount)<<32)|info->createFlags);
            }
            if(FAILED(made))made=s.device11->CreateTexture2D(&desc,nullptr,&image.d11);
            // D3D11 rejects SHARED_NTHANDLE on depth-stencil textures. Keep the
            // game's depth swapchain alive on the game device as unshared and
            // omit optional XrCompositionLayerDepthInfoKHR on split delivery.
            if(FAILED(made) && is_depth_chain && (&image==chain->images.data()) &&
               s.delivery_device11.Get()!=s.device11.Get() &&
               (desc.MiscFlags&D3D11_RESOURCE_MISC_SHARED_NTHANDLE)) {
                desc.MiscFlags&=~(D3D11_RESOURCE_MISC_SHARED|D3D11_RESOURCE_MISC_SHARED_NTHANDLE|
                    D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX);
                made=s.device11->CreateTexture2D(&desc,nullptr,&image.d11);
                if(SUCCEEDED(made))chain->unshared_d11_depth=true;
            }
            if(FAILED(made))break;
        }
    }
    if(FAILED(made))return abandon(XR_ERROR_RUNTIME_FAILURE);
    if(off_map) {
        lock.lock();
        if(stop_epoch!=s.stop_epoch || (was_running && s.stopping)) {
            lock.unlock();return abandon(XR_ERROR_SESSION_NOT_RUNNING);
        }
    }
    if(pooled) {
        chain->handle=reinterpret_cast<XrSwapchain>(chain.get());
        if(s.chains.contains(chain->handle))return abandon(XR_ERROR_RUNTIME_FAILURE);
        if(!reserved_owner)++endpoint.publication_owners;
        if(created)s.publication_pools.push_back(chain->publication);
    } else if(app_sink_pool) {
        chain->handle=endpoint.handle;
        if(s.chains.contains(chain->handle))return abandon(XR_ERROR_RUNTIME_FAILURE);
        endpoint.publication_source=chain->handle;
        endpoint.publication_owners=1;
        s.publication_pools.push_back(chain->publication);
    }
    s.chains.emplace(chain->handle,chain);*output=chain->handle;
    // Allocation-only F9 witness: source, virtual buffer, actual XR sink.
    // No per-frame query, additional sampler or delivery callback is installed.
    if(pooled && s.tracing())s.options.trace(27,xr_handle_bits(publication_source),
        static_cast<std::int64_t>(xr_handle_bits(chain->handle)),static_cast<std::int64_t>(xr_handle_bits(endpoint.handle)));
    return XR_SUCCESS;
    } catch(...) {return abandon(XR_ERROR_RUNTIME_FAILURE);}
}
XrResult PrivateOpenXrRuntime::destroy_swapchain(XrSwapchain handle) {
    return destroy_swapchain_impl(handle,true);
}
XrResult PrivateOpenXrRuntime::try_destroy_swapchain(XrSwapchain handle) {
    return destroy_swapchain_impl(handle,false);
}
XrResult PrivateOpenXrRuntime::destroy_swapchain_impl(XrSwapchain handle,bool blocking) {
    auto& s=*impl_;std::unique_lock lock(s.mutex,std::defer_lock);
    if(blocking)lock.lock();else if(!lock.try_lock())return XR_ERROR_CALL_ORDER_INVALID;
    auto it=s.chains.find(handle);if(it==s.chains.end())return XR_ERROR_HANDLE_INVALID;
    const auto idle=[&]{return !it->second->consumers && std::none_of(it->second->images.begin(),it->second->images.end(),[](auto& i){return i.readers!=0;});};
    if(!blocking && (s.stopping || !idle()))return XR_ERROR_CALL_ORDER_INVALID;
    auto chain=it->second;chain->destroying=true;
    if(s.stopping){lock.unlock();stop();lock.lock();}
    if(blocking)s.changed.wait(lock,[&]{return !chain->consumers && std::none_of(chain->images.begin(),chain->images.end(),[](auto& i){return i.readers!=0;});});
    s.chains.erase(handle);
    auto publication=chain->publication;
    if(publication && --publication->publication_owners)return XR_SUCCESS;
    const auto native=publication?publication->handle:handle;
    Impl::OptionalWork optional_work(s,!blocking);
    lock.unlock();return s.options.real.destroy(native);
}
XrResult PrivateOpenXrRuntime::enumerate_images(XrSwapchain handle,std::uint32_t capacity,std::uint32_t* count,XrSwapchainImageBaseHeader* output) {
    auto& s=*impl_;std::scoped_lock lock(s.mutex);auto it=s.chains.find(handle);if(it==s.chains.end())return XR_ERROR_HANDLE_INVALID;
    if(!count)return XR_ERROR_VALIDATION_FAILURE;*count=static_cast<unsigned>(it->second->images.size());if(!capacity)return XR_SUCCESS;
    if(capacity<*count)return XR_ERROR_SIZE_INSUFFICIENT;if(!output)return XR_ERROR_VALIDATION_FAILURE;
    for(unsigned i=0;i<*count;++i)if(s.d12()) {
        auto* image=reinterpret_cast<XrSwapchainImageD3D12KHR*>(output)+i;if(image->type!=XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR)return XR_ERROR_VALIDATION_FAILURE;image->texture=it->second->images[i].d12.Get();
    } else {
        auto* image=reinterpret_cast<XrSwapchainImageD3D11KHR*>(output)+i;if(image->type!=XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR)return XR_ERROR_VALIDATION_FAILURE;image->texture=it->second->images[i].d11.Get();
    }
    return XR_SUCCESS;
}
XrResult PrivateOpenXrRuntime::acquire_image(XrSwapchain handle,const XrSwapchainImageAcquireInfo* info,std::uint32_t* output) {
    return acquire_image_impl(handle,info,output,true);
}
XrResult PrivateOpenXrRuntime::try_acquire_image(XrSwapchain handle,const XrSwapchainImageAcquireInfo* info,std::uint32_t* output) {
    return acquire_image_impl(handle,info,output,false);
}
XrResult PrivateOpenXrRuntime::acquire_image_impl(XrSwapchain handle,const XrSwapchainImageAcquireInfo* info,std::uint32_t* output,bool blocking) {
    if(!valid(info,XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO) || !output)return XR_ERROR_VALIDATION_FAILURE;
    auto& s=*impl_;std::unique_lock lock(s.mutex);auto it=s.chains.find(handle);if(it==s.chains.end())return XR_ERROR_HANDLE_INVALID;auto chain=it->second;
    if((chain->info.createFlags&XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT) && chain->released)return XR_ERROR_CALL_ORDER_INVALID;
    // End references the most recently released image, even when the app has
    // already acquired its NEXT render target. Never choose that release as
    // the next target under pressure while older images are still being read.
    // Internal single-image outputs keep their explicit release/End/copy cycle.
    if(chain->optional_ui)s.completed_ui_image(*chain);
    const auto held_release=[&](unsigned index){return chain->images.size()>1 &&
        (chain->released==index || (chain->optional_ui && chain->completed_ui==index));};
    auto available=[&]() -> std::optional<unsigned> {
        for(unsigned n=0;n<chain->images.size();++n){auto index=(chain->cursor+n)%chain->images.size();auto& image=chain->images[index];if(!held_release(index) && !image.acquired && !image.readers)return static_cast<unsigned>(index);}return {};
    };
    bool all_acquired=true;
    for(unsigned index=0;index<chain->images.size();++index)if(!held_release(index) && !chain->images[index].acquired){all_acquired=false;break;}
    if(all_acquired)return XR_ERROR_CALL_ORDER_INVALID;
    if(!blocking && !((s.running && s.stopping) || chain->destroying || available().has_value()))
        return XR_TIMEOUT_EXPIRED;
    s.changed.wait(lock,[&]{return (s.running && s.stopping) || chain->destroying || available().has_value();});
    if(s.running && s.stopping)return XR_FAILED(s.failure)?s.failure:XR_ERROR_SESSION_NOT_RUNNING;if(chain->destroying)return XR_ERROR_HANDLE_INVALID;
    auto index=*available();chain->images[index].acquired=true;chain->images[index].waited=false;chain->acquired.push_back(index);chain->cursor=(index+1)%chain->images.size();*output=index;
    std::shared_ptr<void> released_keepalive;
    if(chain->external_backing) {
        chain->images[index].d12.Reset();
        released_keepalive=std::move(chain->images[index].external_keepalive);
    }
    lock.unlock();
    released_keepalive.reset();
    return XR_SUCCESS;
}
XrResult PrivateOpenXrRuntime::wait_image(XrSwapchain handle,const XrSwapchainImageWaitInfo* info) {
    if(!info || info->type!=XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO || info->next)return XR_ERROR_VALIDATION_FAILURE;
    auto& s=*impl_;std::scoped_lock lock(s.mutex);auto it=s.chains.find(handle);if(it==s.chains.end())return XR_ERROR_HANDLE_INVALID;
    for(auto index:it->second->acquired)if(!it->second->images[index].waited){it->second->images[index].waited=true;return XR_SUCCESS;}return XR_ERROR_CALL_ORDER_INVALID;
}
XrResult PrivateOpenXrRuntime::release_image(XrSwapchain handle,const XrSwapchainImageReleaseInfo* info) {
    if(!valid(info,XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO))return XR_ERROR_VALIDATION_FAILURE;
    auto& s=*impl_;std::scoped_lock lock(s.mutex);auto it=s.chains.find(handle);if(it==s.chains.end())return XR_ERROR_HANDLE_INVALID;auto& chain=*it->second;
    if(chain.acquired.empty() || !chain.images[chain.acquired.front()].waited)return XR_ERROR_CALL_ORDER_INVALID;
    auto index=chain.acquired.front();
    if(s.options.independent_pacing && s.d12()) {
        // Scope the marker to THIS release, before the game queues its next
        // rendering. EndFrame may arrive much later on the completion thread.
        const auto value=s.ready_serial+1;
        const auto result=s.producer_queue12->Signal(s.ready12.Get(),value);
        if(FAILED(result))return XR_ERROR_RUNTIME_FAILURE;
        s.ready_serial=value;chain.images[index].ready12_value=value;
    }
    if(s.options.d11_release_readiness && !s.d12()) {
        const auto value=s.ready_serial+1;
        const auto result=s.context11->Signal(s.ready11.Get(),value);s.context11->Flush();
        if(FAILED(result))return XR_ERROR_RUNTIME_FAILURE;
        s.ready_serial=value;chain.images[index].ready11_value=value;
    }
    chain.images[index].publication_fence.Reset();chain.images[index].publication_value=0;
    if(chain.optional_ui)chain.images[index].ui_publication=++chain.ui_publications;
    chain.acquired.pop_front();chain.images[index].acquired=false;chain.images[index].waited=false;++chain.images[index].generation;chain.released=index;s.changed.notify_all();return XR_SUCCESS;
}
XrResult PrivateOpenXrRuntime::release_completed_image12(XrSwapchain handle,
    const XrSwapchainImageReleaseInfo* info,std::uint32_t index,ID3D12Resource* image,
    ID3D12Fence* fence,std::uint64_t value) {
    if(!valid(info,XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO) || !image || !fence || !value || value==UINT64_MAX)
        return XR_ERROR_VALIDATION_FAILURE;
    auto& s=*impl_;std::scoped_lock lock(s.mutex);
    if(!s.options.independent_pacing || !s.d12())return XR_ERROR_FUNCTION_UNSUPPORTED;
    auto it=s.chains.find(handle);if(it==s.chains.end())return XR_ERROR_HANDLE_INVALID;
    auto& chain=*it->second;
    if(chain.acquired.empty() || chain.acquired.front()!=index ||
        !chain.images[index].waited || chain.images[index].d12.Get()!=image)return XR_ERROR_CALL_ORDER_INVALID;
    const auto completed=fence->GetCompletedValue();
    if(completed==UINT64_MAX)return XR_ERROR_RUNTIME_FAILURE;
    if(completed<value)return XR_ERROR_CALL_ORDER_INVALID;
    auto& released=chain.images[index];released.ready12_value=0;
    released.publication_fence.Reset();released.publication_value=0;
    chain.acquired.pop_front();released.acquired=false;released.waited=false;
    ++released.generation;chain.released=index;s.changed.notify_all();return XR_SUCCESS;
}
XrResult PrivateOpenXrRuntime::release_external_image12(XrSwapchain handle,
    const XrSwapchainImageReleaseInfo* info,std::uint32_t index,ID3D12Resource* image,
    ID3D12Fence* fence,std::uint64_t value,std::shared_ptr<void> keepalive) {
    if(!valid(info,XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO) || !image || !fence || !value || value==UINT64_MAX)
        return XR_ERROR_VALIDATION_FAILURE;
    std::shared_ptr<void> previous_keepalive;
    {
        auto& s=*impl_;std::scoped_lock lock(s.mutex);
        if(!s.options.independent_pacing || !s.d12())return XR_ERROR_FUNCTION_UNSUPPORTED;
        auto it=s.chains.find(handle);if(it==s.chains.end())return XR_ERROR_HANDLE_INVALID;
        auto& chain=*it->second;
        if(!chain.external_backing || chain.acquired.empty() || chain.acquired.front()!=index ||
            !chain.images[index].waited)return XR_ERROR_CALL_ORDER_INVALID;
        const auto completed=fence->GetCompletedValue();
        if(completed==UINT64_MAX)return XR_ERROR_RUNTIME_FAILURE;
        if(completed<value)return XR_ERROR_CALL_ORDER_INVALID;
        auto& released=chain.images[index];
        released.d12=image;
        previous_keepalive=std::move(released.external_keepalive);
        released.external_keepalive=std::move(keepalive);
        released.ready12_value=0;
        released.publication_fence.Reset();released.publication_value=0;
        chain.acquired.pop_front();released.acquired=false;released.waited=false;
        ++released.generation;chain.released=index;s.changed.notify_all();
    }
    previous_keepalive.reset();
    return XR_SUCCESS;
}
XrResult PrivateOpenXrRuntime::release_completed_image(XrSwapchain handle,
    const XrSwapchainImageReleaseInfo* info,std::uint32_t index,ID3D11Texture2D* published_image,
    ID3D12Fence* fence,std::uint64_t value) {
    if(!valid(info,XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO) || !published_image || !fence || !value)return XR_ERROR_VALIDATION_FAILURE;
    auto& s=*impl_;std::scoped_lock lock(s.mutex);
    if(!s.options.d11_release_readiness || s.d12())return XR_ERROR_FUNCTION_UNSUPPORTED;
    auto it=s.chains.find(handle);if(it==s.chains.end())return XR_ERROR_HANDLE_INVALID;
    auto& chain=*it->second;
    if(chain.acquired.empty() || chain.acquired.front()!=index ||
        !chain.images[index].waited || chain.images[index].d11.Get()!=published_image)return XR_ERROR_CALL_ORDER_INVALID;
    const auto completed=fence->GetCompletedValue();
    if(completed==UINT64_MAX)return XR_ERROR_RUNTIME_FAILURE;
    if(completed<value)return XR_ERROR_CALL_ORDER_INVALID;
    // Zero is an observed-complete proof, not a pending value to be signalled.
    chain.images[index].ready11_value=0;
    chain.images[index].publication_fence.Reset();chain.images[index].publication_value=0;
    chain.acquired.pop_front();
    chain.images[index].acquired=false;chain.images[index].waited=false;
    ++chain.images[index].generation;chain.released=index;s.changed.notify_all();return XR_SUCCESS;
}
XrResult PrivateOpenXrRuntime::release_queued_image(XrSwapchain handle,
    const XrSwapchainImageReleaseInfo* info,std::uint32_t index,ID3D11Texture2D* published_image,
    ID3D12Fence* fence,std::uint64_t value) {
    if(!valid(info,XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO) || !published_image || !fence || !value || value==UINT64_MAX)
        return XR_ERROR_VALIDATION_FAILURE;
    auto& s=*impl_;std::scoped_lock lock(s.mutex);
    if(!s.options.d11_release_readiness || s.d12())return XR_ERROR_FUNCTION_UNSUPPORTED;
    auto it=s.chains.find(handle);if(it==s.chains.end())return XR_ERROR_HANDLE_INVALID;
    auto& chain=*it->second;
    if(chain.acquired.empty() || chain.acquired.front()!=index ||
        !chain.images[index].waited || chain.images[index].d11.Get()!=published_image)return XR_ERROR_CALL_ORDER_INVALID;
    const auto completed=fence->GetCompletedValue();if(completed==UINT64_MAX)return XR_ERROR_RUNTIME_FAILURE;
    auto& image=chain.images[index];image.ready11_value=0;
    image.publication_fence=fence;image.publication_value=value;
    chain.acquired.pop_front();image.acquired=false;image.waited=false;
    ++image.generation;chain.released=index;s.changed.notify_all();return XR_SUCCESS;
}
std::optional<std::vector<PrivateOpenXrRuntime::SwapchainMapping>> PrivateOpenXrRuntime::native_swapchain_mapping() const {
    std::unique_lock lock(impl_->mutex,std::try_to_lock);
    if(!lock.owns_lock())return std::nullopt;
    std::vector<SwapchainMapping> result;result.reserve(impl_->chains.size());
    for(const auto& [handle,chain]:impl_->chains)result.push_back({handle,Impl::destination(*chain).handle});
    return result;
}
PrivateOpenXrRuntime::FailureDiagnostic PrivateOpenXrRuntime::last_failure() const noexcept {
    std::scoped_lock lock(impl_->mutex);
    return {impl_->failure,impl_->failure_site};
}
bool PrivateOpenXrRuntime::owns(XrSwapchain handle) const {std::scoped_lock lock(impl_->mutex);return impl_->chains.contains(handle);}
} // namespace xrfg
