#include "xrfg/private_openxr_runtime.hpp"
#include "xrfg/private_refresh_wait_policy.hpp"
#include "xrfg/interface_metrics.hpp"
#include "xrfg/private_delivery_queue.hpp"
#include "xrfg/d3d11_d3d12_interop.hpp"
#include "xrfg/d3d12_history.hpp"
#include "xrfg/owned_d11_output.hpp"
#include "xrfg/d3d12_native_binding.hpp"
#include "d3d12_reported_device_alias.hpp"
#include <wrl/client.h>
#include <dxgi1_4.h>
#include <d3d12sdklayers.h>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <future>
#include <map>
#include <mutex>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace std::chrono_literals;
namespace {
void check(bool condition,const char* message){if(!condition){std::fprintf(stderr,"FAIL: %s\n",message);std::fflush(stderr);std::_Exit(1);}}
void ok(HRESULT result,const char* message){check(SUCCEEDED(result),message);}
void xr_ok(XrResult result,const char* message){if(XR_FAILED(result))std::fprintf(stderr,"XR result=%d: %s\n",result,message);check(XR_SUCCEEDED(result),message);}
std::int64_t ns(){LARGE_INTEGER q{},f{};QueryPerformanceCounter(&q);QueryPerformanceFrequency(&f);return q.QuadPart/f.QuadPart*1'000'000'000LL+q.QuadPart%f.QuadPart*1'000'000'000LL/f.QuadPart;}
std::int64_t period=11'111'111;
constexpr std::int64_t epoch=1'000'000'000'000LL;
bool native_contract_fixture_mode{},native_adaptive_wait_fixture_mode{};
bool native_director_only_fixture_mode{};
bool independent_fixture_mode{};
bool independent_fixture_d11_delivery{};
bool independent_fixture_binding_queue_handoff{};
bool independent_fixture_fg_copy_queue{};
bool independent_fixture_late_readiness{};
bool share_source_native_sink_fixture_mode{};
bool hold_shared_sink_until_end_fixture_mode{};
bool independent_fixture_vdxr{};
bool independent_fixture_strandxr{};
bool independent_fixture_steamvr{};
bool independent_fixture_pimax{};
std::atomic_uint independent_fixture_buffer{};
std::atomic_bool independent_fixture_auto{};
std::atomic<std::int64_t> independent_fixture_begin_work{};
struct Chain {
    std::vector<ComPtr<ID3D12Resource>> d12;
    std::vector<ComPtr<ID3D11Texture2D>> d11;
    unsigned acquired{},released{};bool owned{},waited{};
    bool static_image{};unsigned acquisitions{};
    D3D12_RESOURCE_STATES state{D3D12_RESOURCE_STATE_RENDER_TARGET};
};
struct Fixture;
Fixture* current;
struct Fixture {
    bool native12;
    bool osr_content_timestamps{};
    std::atomic<XrTime> last_osr_native_prediction{};
    ComPtr<ID3D12Device> device12;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandQueue> delivery_queue;
    ComPtr<ID3D12Fence> fence,gate;
    std::uint64_t serial{};
    HANDLE event{CreateEventW(nullptr,FALSE,FALSE,nullptr)};
    HANDLE preparation_timer{CreateWaitableTimerExW(nullptr,nullptr,0x2,TIMER_ALL_ACCESS)}; // high resolution
    HANDLE frame_wait_timer{CreateWaitableTimerExW(nullptr,nullptr,0x2,TIMER_ALL_ACCESS)};
    ComPtr<ID3D11Device> device11;
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11Device> source_device11;
    ComPtr<ID3D11DeviceContext> source_context11;
    std::unordered_map<XrSwapchain,Chain> chains;
    std::uintptr_t next_handle{100};
    std::recursive_mutex gpu;
    std::mutex mutex,protocol;
    std::condition_variable changed;
    std::atomic_bool block_end{true},end_entered{},fail_end{};
    std::atomic_uint real_acquires{},real_waits{},real_begins{},real_ends{};
    bool independent_mode{independent_fixture_mode};
    std::atomic_uint native_releases{},replayed_ends{};
    const XrCompositionLayerBaseHeader* const* previous_end_layers{};
    std::atomic_uint refuse_end_call{},refuse_end_count{1};
    XrResult refused_end_result{XR_ERROR_SWAPCHAIN_RECT_INVALID};
    std::atomic<std::int64_t> native_wait_tick_ns{}; // layer fixture's throttling runtime
    bool cycle_waited{},cycle_begun{};
    unsigned successful_waits{};
    std::atomic_bool throttled{true};
    std::int64_t mock_consumption_deadline{};
    unsigned mock_consumed{},mock_missed{};
    std::vector<std::int64_t> mock_end_deadlines;
    bool reuse_current_real_image{};
    std::atomic_int slow_image_wait_ms{};
    std::atomic_int slow_frame_wait_ms{};
    std::atomic_uint fail_wait_call{},fail_begin_call{};
    std::function<int(unsigned)> frame_wait_us;
    std::atomic<DWORD> preparation_thread{},delivery_thread{},wait_thread{};
    std::atomic_uint empty_ends{};
    std::atomic<std::uint64_t> wait_input_ordinal{},begun_input_ordinal{};
    std::atomic_uint discarded_clocks{};
    std::atomic_bool stale_next_clock{};
    std::atomic_bool expired_until_end{},expired_clears_on_end{true};
    // Waits [stall_from,stall_from+stall_count) block stall_us and return an
    // already expired cycle, as SteamVR with VRto3D did on a 165Hz 3D monitor.
    std::atomic_uint stall_from{},stall_count{},stalled_waits{},stalled_traces{};
    std::atomic_int stall_us{};
    std::atomic_bool allow_expired_end{};
    std::atomic_bool native_should_render{true};
    std::atomic<std::int64_t> prediction_horizon_ns{};
    std::atomic_bool advance_prediction_by_period{};
    std::atomic<std::int64_t> display_step_override_ns{};
    std::function<std::int64_t(unsigned)> period_override_fn;
    std::function<bool(unsigned)> duplicate_prediction_wait;
    std::unordered_map<std::uint64_t,unsigned> window_renewals;
    std::unordered_map<std::uint64_t,std::int64_t> copy_ready_times,native_wait_entries;
    std::vector<std::int64_t> native_windows,native_wait_to_end;
    unsigned expected_views{1};
    unsigned native_image_count{2};
    bool native_force_single_mip{false};
    std::function<XrResult(XrSwapchain,unsigned)> release_callback;
    std::function<void()> create_callback;
    std::atomic_uint ignored_optional_lateness{};
    std::function<void(unsigned)> begin_callback;
    std::function<void(unsigned)> wait_return_callback;
    std::function<void(std::int64_t)> end_block_callback;
    std::function<void()> after_head_ready;
    std::function<void(std::uint64_t)> preparation_callback;
    std::function<void(std::uint64_t)> prepared_callback;
    std::function<void(XrSwapchain,unsigned)> image_wait_callback;
    std::function<void(const XrFrameEndInfo*)> inspect_layers;
    std::vector<unsigned> pixels,overlay_pixels,right_pixels;
    std::vector<std::array<XrSwapchain,2>> stereo_handles;
    std::size_t native_chain_limit{1000};
    std::vector<float> positions;
    std::vector<std::array<float,2>> panel_positions;
    std::vector<std::int64_t> handoffs,submit_receipts;
    std::vector<bool> director_policies;
    std::int64_t simulated_submit_ns{};
    std::function<int(unsigned)> end_work_us;
    std::vector<std::int64_t> buffer_reserves,buffer_refills;
    std::function<void(int,std::uint64_t,std::int64_t)> diagnostic_work;
    std::atomic_uint copy_clock_receipts{};
    std::vector<XrTime> targets;
    XrTime raw_prediction{},begun_prediction{};
    unsigned advanced_predictions{};
    std::int64_t wait_return{},begun_wait_return{},prediction_age_limit{};
    std::vector<std::int64_t> prediction_ages;
    std::vector<std::int64_t> refill_margins;
    std::vector<std::int64_t> native_margins;
    std::vector<std::array<std::int64_t,3>> residence_samples;
    std::atomic_uint residence_sample_count{};
    std::vector<std::array<std::int64_t,3>> spacing_samples;
    std::vector<std::int64_t> work_margins;
    std::atomic_uint source_ready_events{},pending_source_events{};
    std::int64_t physical_origin{};
    std::atomic_bool physical_clock_enabled{true};
    std::atomic_bool physical_clock_streaming{false};
    std::atomic_uint overlapped_wait_count{};
    std::shared_ptr<xrfg::PrivateOpenXrRuntime> transport;
    explicit Fixture(bool d12,bool split=true,std::function<int(unsigned)> variable_wait={},bool physical_clock=false,bool diagnostics=true,bool release_readiness=false,std::size_t capacity=3,bool adaptive_buffer=false,bool d11_pair_copies=false):native12(d12),frame_wait_us(std::move(variable_wait)) {
        current=this;
        if(d12) {
            ComPtr<IDXGIAdapter> software;
            if(std::getenv("XRFG_TEST_WARP")){
                ComPtr<IDXGIFactory4> factory;ok(CreateDXGIFactory2(0,IID_PPV_ARGS(&factory)),"software fixture factory");
                ok(factory->EnumWarpAdapter(IID_PPV_ARGS(&software)),"WARP software adapter");
            }
            ok(D3D12CreateDevice(software.Get(),D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&device12)),"actual D3D12 device");
            D3D12_COMMAND_QUEUE_DESC desc{};desc.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;
            ok(device12->CreateCommandQueue(&desc,IID_PPV_ARGS(&queue)),"queue");
            if(split) {
                D3D12_FEATURE_DATA_COMMAND_QUEUE_PRIORITY priority{desc.Type,D3D12_COMMAND_QUEUE_PRIORITY_HIGH,FALSE};
                const bool high=SUCCEEDED(device12->CheckFeatureSupport(D3D12_FEATURE_COMMAND_QUEUE_PRIORITY,&priority,sizeof(priority))) && priority.PriorityForTypeIsSupported;
                ok(xrfg::create_private_delivery_queue(desc,high,[&](const D3D12_COMMAND_QUEUE_DESC& requested){return device12->CreateCommandQueue(&requested,IID_PPV_ARGS(delivery_queue.ReleaseAndGetAddressOf()));}),"independent priority delivery queue");
            }
            ok(device12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)),"test fence");
            ok(device12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&gate)),"GPU gate");
        } else {
            D3D_FEATURE_LEVEL level{};
            ok(D3D11CreateDevice(nullptr,std::getenv("XRFG_TEST_WARP")?D3D_DRIVER_TYPE_WARP:D3D_DRIVER_TYPE_HARDWARE,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,nullptr,0,D3D11_SDK_VERSION,&device11,&level,&context),"actual D3D11 device");
            if(independent_fixture_d11_delivery)
                ok(D3D11CreateDevice(nullptr,std::getenv("XRFG_TEST_WARP")?D3D_DRIVER_TYPE_WARP:D3D_DRIVER_TYPE_HARDWARE,nullptr,D3D11_CREATE_DEVICE_BGRA_SUPPORT,nullptr,0,D3D11_SDK_VERSION,&source_device11,&level,&source_context11),"separate source D11 device");
        }
        xrfg::PrivateOpenXrRuntime::Options options;
        options.real={reinterpret_cast<XrInstance>(1),reinterpret_cast<XrSession>(2),wait,begin,end,create,destroy,enumerate,acquire,wait_image,release,to_qpc};
        options.device12=device12.Get();options.queue12=delivery_queue?delivery_queue.Get():queue.Get();options.producer_queue12=queue.Get();options.device11=device11.Get();options.context11=context.Get();
        if(source_device11){options.device11=source_device11.Get();options.context11=source_context11.Get();options.delivery_device11=device11.Get();options.delivery_context11=context.Get();}
        options.d11_release_readiness=release_readiness;
        options.physical_period=[]{return independent_fixture_mode?0:period;};options.capacity=capacity;
        options.independent_pacing=independent_fixture_mode;
        options.pipeline_d11_pair_copies=d11_pair_copies;
        if(independent_fixture_fg_copy_queue)options.fg_copy_queue12=queue.Get();
        options.release_on_binding_queue_submit=d12 && independent_fixture_binding_queue_handoff;
        options.release_on_d11_binding_submit=source_device11 && independent_fixture_binding_queue_handoff;
        options.late_guided_readiness=[]{return independent_fixture_late_readiness;};
        if(!independent_fixture_auto)options.independent_buffer=[]{return independent_fixture_buffer.load();};
        options.adaptive_buffer=adaptive_buffer;
        options.native_frame_contract=native_contract_fixture_mode;
        options.native_adaptive_wait_lookahead=native_adaptive_wait_fixture_mode;
        options.native_director_only=native_director_only_fixture_mode;
        options.share_source_native_sink=share_source_native_sink_fixture_mode;
        options.hold_shared_sink_until_end=hold_shared_sink_until_end_fixture_mode;
        options.virtual_desktop_runtime=independent_fixture_vdxr;
        options.strandxr_runtime=independent_fixture_strandxr;
        options.steamvr_runtime=independent_fixture_steamvr;
        options.pimax_runtime=independent_fixture_pimax;
        if(physical_clock) {
            physical_origin=ns();
            options.physical_clock=[this]() -> std::optional<xrfg::PrivatePhysicalClock> {
                if(!physical_clock_enabled)return {};
                const auto n=std::max(std::int64_t{},(ns()-physical_origin)/period);
                return xrfg::PrivatePhysicalClock{physical_origin+n*period,period,1000+static_cast<std::uint64_t>(n),physical_clock_streaming.load()};
            };
        }
        options.trace=[this](int stage,std::uint64_t seq,std::int64_t at,std::int64_t margin){if(stage==5)copy_ready_times[seq]=ns();if(stage==7)native_wait_entries[seq]=at;if(stage==10){if(margin)++pending_source_events;++source_ready_events;}if(stage==19)work_margins.push_back(margin);if(stage==11)refill_margins.push_back(margin);if(stage==17)native_margins.push_back(margin);if(stage==18)wait_input_ordinal=seq;if(stage==25)++window_renewals[seq];if(stage==45)++stalled_traces;if(stage==4) {preparation_thread=GetCurrentThreadId();if(after_head_ready)after_head_ready();if(preparation_callback)preparation_callback(seq);}if(stage==5 && prepared_callback)prepared_callback(seq);};
        const auto original_trace=options.trace;
        options.trace=[this,original_trace](int stage,std::uint64_t seq,std::int64_t at,std::int64_t margin) {
            original_trace(stage,seq,at,margin);
            if(stage==66)std::fprintf(stderr,"DEADLINE_DROP seq=%llu late_ms=%.4f\n",seq,(margin-at)/1e6);
            if(diagnostic_work)diagnostic_work(stage,seq,at);
            if(stage==32){check(at>0 && margin>=at,"GPU copy timestamps calibrated and ordered");++copy_clock_receipts;}
            if(stage==29)buffer_reserves.push_back(at);
            if(stage==30)buffer_refills.push_back(margin);
            if(stage==96) {
                residence_samples.push_back({std::int64_t(seq),at,margin});
                residence_sample_count.store(unsigned(residence_samples.size()),std::memory_order_release);
            }
            if(stage==97)spacing_samples.push_back({std::int64_t(seq),at,margin});
            if(stage==101)++ignored_optional_lateness;
        };
        if(!diagnostics)options.trace_enabled=[]{return false;};
        transport=std::make_shared<xrfg::PrivateOpenXrRuntime>(std::move(options));
        ok(transport->initialize(),"initialize actual private endpoint");xr_ok(transport->start(),"start endpoint");
    }
    ~Fixture(){unblock();if(gate)gate->Signal(1);if(transport)transport->stop();transport.reset();CloseHandle(event);if(preparation_timer)CloseHandle(preparation_timer);if(frame_wait_timer)CloseHandle(frame_wait_timer);current=nullptr;}
    void gpu_wait(ID3D12CommandQueue* target=nullptr) {
        if(!target)target=queue.Get();const auto expected=++serial;
        ok(target->Signal(fence.Get(),expected),"test signal");
        while(fence->GetCompletedValue()<expected) {
            ok(fence->SetEventOnCompletion(expected,event),"test event");
            check(WaitForSingleObject(event,5000)==WAIT_OBJECT_0,"test GPU completion event");
        }
        check(fence->GetCompletedValue()!=UINT64_MAX,"test GPU device remains valid");
    }
    template<class Record> void commands(Record record,ID3D12CommandQueue* target=nullptr) {
        // Guide publication can arrive without the fixture's outer GPU lock.
        // One shared proof fence/event must serialize both producer/native queues.
        std::scoped_lock lock(gpu);
        if(!target)target=queue.Get();
        ComPtr<ID3D12CommandAllocator> allocator;ComPtr<ID3D12GraphicsCommandList> list;
        ok(device12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&allocator)),"test allocator");
        ok(device12->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,allocator.Get(),nullptr,IID_PPV_ARGS(&list)),"test list");
        record(list.Get());ok(list->Close(),"test close");ID3D12CommandList* lists[]={list.Get()};target->ExecuteCommandLists(1,lists);gpu_wait(target);
    }
    unsigned read_pixel(Chain& chain,unsigned x=0,unsigned y=0,unsigned slice=0,unsigned component=0) {
        unsigned color{};
        if(native12) {
            auto source=chain.d12[chain.released];D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;desc.Width=256;desc.Height=1;desc.DepthOrArraySize=desc.MipLevels=1;desc.SampleDesc.Count=1;desc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_READBACK;ComPtr<ID3D12Resource> readback;
            ok(device12->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&readback)),"readback");
            commands([&](ID3D12GraphicsCommandList* list){
                D3D12_RESOURCE_BARRIER b{};b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;b.Transition={source.Get(),D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,chain.state,D3D12_RESOURCE_STATE_COPY_SOURCE};list->ResourceBarrier(1,&b);
                D3D12_TEXTURE_COPY_LOCATION from{};from.pResource=source.Get();from.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;from.SubresourceIndex=slice;
                D3D12_TEXTURE_COPY_LOCATION to{};to.pResource=readback.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;to.PlacedFootprint.Footprint={DXGI_FORMAT_R8G8B8A8_UNORM,1,1,1,256};D3D12_BOX box{x,y,0,x+1,y+1,1};list->CopyTextureRegion(&to,0,0,0,&from,&box);
                std::swap(b.Transition.StateBefore,b.Transition.StateAfter);list->ResourceBarrier(1,&b);
            },delivery_queue.Get());
            void* data{};ok(readback->Map(0,nullptr,&data),"map readback");color=static_cast<unsigned char*>(data)[component];readback->Unmap(0,nullptr);
        } else {
            auto source=chain.d11[chain.released];D3D11_TEXTURE2D_DESC desc{};source->GetDesc(&desc);desc.BindFlags=desc.MiscFlags=0;desc.Usage=D3D11_USAGE_STAGING;desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;ComPtr<ID3D11Texture2D> readback;
            ok(device11->CreateTexture2D(&desc,nullptr,&readback),"D11 readback");context->CopyResource(readback.Get(),source.Get());D3D11_MAPPED_SUBRESOURCE mapped{};ok(context->Map(readback.Get(),slice,D3D11_MAP_READ,0,&mapped),"D11 map");color=*(static_cast<unsigned char*>(mapped.pData)+y*mapped.RowPitch+x*4+component);context->Unmap(readback.Get(),slice);
        }
        return color;
    }
    static XrResult XRAPI_CALL wait(XrSession,const XrFrameWaitInfo*,XrFrameState* output) {
        auto& f=*current;f.wait_thread=GetCurrentThreadId();const auto n=++f.real_waits;
        if(f.fail_wait_call==n)return XR_ERROR_RUNTIME_FAILURE;
        const bool stalled=f.stall_count && n>=f.stall_from && n<f.stall_from+f.stall_count;
        if(stalled)++f.stalled_waits;
        const auto delay=stalled?f.stall_us.load():f.frame_wait_us?f.frame_wait_us(n):f.slow_frame_wait_ms.load()*1000;
        if(delay){LARGE_INTEGER due{};due.QuadPart=-delay*10LL;check(f.frame_wait_timer && SetWaitableTimer(f.frame_wait_timer,&due,0,nullptr,nullptr,FALSE),"precise runtime delay");check(WaitForSingleObject(f.frame_wait_timer,1000)==WAIT_OBJECT_0,"runtime delay completed");}
        std::scoped_lock protocol(f.protocol);
        check(!f.cycle_waited && f.real_begins==f.successful_waits,"one real Wait, after prior Begin; it may overlap prior End");++f.successful_waits;f.cycle_waited=true;
        if(f.cycle_begun)++f.overlapped_wait_count;
        // Vary the runtime horizon while retaining the monotonic prediction
        // required by OpenXR. XR time deliberately has another epoch than QPC.
        if(f.expired_until_end.load()) {
            const auto stale=epoch+ns()-500'000'000;
            f.raw_prediction=f.raw_prediction>0 && f.raw_prediction<epoch+ns()-100'000'000?f.raw_prediction+1:stale;
        } else if(n>1 && f.duplicate_prediction_wait && f.duplicate_prediction_wait(n)) {
            f.raw_prediction+=1;
        } else if(n>1 && (stalled || f.stale_next_clock.exchange(false)))f.raw_prediction+=period;
        else {
            const auto override_step=f.display_step_override_ns.load();
            const auto floor_step=override_step>0?override_step:((n>1 && f.advance_prediction_by_period.load())?period:std::int64_t{1});
            f.raw_prediction=std::max(f.raw_prediction+floor_step,epoch+ns()+(f.prediction_horizon_ns?f.prediction_horizon_ns.load():((!f.throttled || n%2)?period:period*3)));
        }
        const auto reported_period=f.period_override_fn?f.period_override_fn(n):((!f.throttled || n%2)?period:period*2);
        output->predictedDisplayTime=f.raw_prediction;output->predictedDisplayPeriod=reported_period;output->shouldRender=f.native_should_render?XR_TRUE:XR_FALSE;f.wait_return=ns();
        if(f.wait_return_callback)f.wait_return_callback(n);
        return XR_SUCCESS;
    }
    static XrResult XRAPI_CALL begin(XrSession,const XrFrameBeginInfo*) {
        auto& f=*current;bool discarded{};unsigned ordinal{};
        {
            std::scoped_lock protocol(f.protocol);
            check(f.cycle_waited,"real Begin follows exactly one successful Wait");
            if(f.fail_begin_call==f.real_begins+1) {
                f.fail_begin_call=0;return XR_ERROR_RUNTIME_FAILURE;
            }
            discarded=f.cycle_begun;if(discarded)++f.discarded_clocks;
            f.cycle_waited=false;f.cycle_begun=true;f.begun_prediction=f.raw_prediction;
            f.begun_wait_return=f.wait_return;
            f.begun_input_ordinal=std::max(f.begun_input_ordinal.load(),f.wait_input_ordinal.load());
            ordinal=++f.real_begins;
        }
        if(const auto work=independent_fixture_begin_work.load()) {
            const auto until=ns()+work;while(ns()<until)YieldProcessor();
        }
        f.changed.notify_all();
        if(f.begin_callback)f.begin_callback(ordinal);
        return discarded?XR_FRAME_DISCARDED:XR_SUCCESS;
    }
    unsigned scene_projection_layer{};
    bool extra_projection{};
    bool allow_quad_only{};
    static XrResult XRAPI_CALL end(XrSession,const XrFrameEndInfo* info) {
        // Timestamp native entry before fixture validation/bookkeeping, so its
        // work cannot masquerade as an early subsequent runtime handoff.
        const auto start=ns();
        auto& f=*current;
        const auto end_work=f.simulated_submit_ns+(f.end_work_us?std::int64_t(f.end_work_us(f.real_ends.load()))*1000:0);
        if(info->layerCount && end_work) {
            // Model work inside native End before SteamVR receives both eyes.
            while(ns()<start+end_work)YieldProcessor();
            f.submit_receipts.push_back(ns());
        }
        XrTime prediction{};std::int64_t predicted_at{};
        {std::scoped_lock protocol(f.protocol);check(f.cycle_begun,"real End follows real Begin even if next Wait completed");f.cycle_begun=false;prediction=f.begun_prediction;predicted_at=f.begun_wait_return;}
        if(!info->layerCount){
            check(info->displayTime>0,"empty End requires positive displayTime");
            if(f.expired_clears_on_end.load())f.expired_until_end.store(false);
            ++f.empty_ends;return XR_SUCCESS;
        }
        if(f.osr_content_timestamps)f.last_osr_native_prediction=prediction;
        // Independent replay retains the same owned packet's layer array.
        // A fresh packet owns different metadata even when an immutable native
        // target is reused without another ReleaseSwapchainImage.
        const bool replay=f.independent_mode && f.real_ends && info->layers==f.previous_end_layers;
        if(f.mock_consumption_deadline){f.mock_end_deadlines.push_back(f.mock_consumption_deadline);if(start<=f.mock_consumption_deadline)++f.mock_consumed;else ++f.mock_missed;}
        f.native_windows.push_back(prediction-epoch-start);
        if(prediction<=epoch+start)std::fprintf(stderr,
            "Expired native: D12=%d director=%d content=%u prediction_lead=%.6fms age=%.6fms waits=%u begins=%u discards=%u image_wait=%dms\n",
            f.native12,f.transport?f.transport->director_enabled():false,f.real_ends.load(),
            (prediction-epoch-start)/1e6,(start-predicted_at)/1e6,f.real_waits.load(),f.real_begins.load(),
            f.discarded_clocks.load(),f.slow_image_wait_ms.load());
        check(f.allow_expired_end || prediction>epoch+start,"content requires a current native cycle, not a timestamp advanced on an expired cycle");
        if(f.prediction_age_limit && f.real_ends>=2) {
            f.prediction_ages.push_back(start-predicted_at);
            if(start-predicted_at>f.prediction_age_limit)std::fprintf(stderr,"freshness age%.3fms, limit%.3fms\n",(start-predicted_at)/1e6,f.prediction_age_limit/1e6);
            check(start-predicted_at<=f.prediction_age_limit,"ready output must use a fresh runtime cycle rather than age its prediction through the refresh wait");
        }
        f.delivery_thread=GetCurrentThreadId();
        if(info->layerCount){std::unique_lock lock(f.mutex);f.end_entered=true;f.changed.notify_all();f.changed.wait(lock,[&]{return !f.block_end.load();});}
        if(f.end_block_callback)f.end_block_callback(start);
        if(!f.osr_content_timestamps)
            check(info->displayTime>=prediction && (info->displayTime-prediction)%period==0,"End uses its own runtime prediction, advancing whole physical periods only if expired");
        if(info->displayTime>prediction)++f.advanced_predictions;
        unsigned color{},overlay_color{};bool has_overlay{};float position{};
        if(info->layerCount && !(f.allow_quad_only && info->layers[0]->type==XR_TYPE_COMPOSITION_LAYER_QUAD)) {
            auto* p=reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[f.scene_projection_layer]);
            check(p->type==XR_TYPE_COMPOSITION_LAYER_PROJECTION && p->viewCount==f.expected_views,"owned projection metadata");
            auto& chain=f.chains.at(p->views[0].subImage.swapchain);position=p->views[0].pose.position.x;
            std::scoped_lock lock(f.gpu);
            const auto& left=p->views[0].subImage;
            color=f.read_pixel(chain,left.imageRect.offset.x,left.imageRect.offset.y,left.imageArrayIndex);
            if(p->viewCount==2) {
                const auto& right=p->views[1].subImage;
                if(left.swapchain!=right.swapchain)check(left.imageArrayIndex==0 && right.imageArrayIndex==0,"separate eyes retain array domain");
                const auto right_pixel=f.read_pixel(f.chains.at(right.swapchain),right.imageRect.offset.x,right.imageRect.offset.y,right.imageArrayIndex);
                if(!replay){f.right_pixels.push_back(right_pixel);f.stereo_handles.push_back({p->views[0].subImage.swapchain,p->views[1].subImage.swapchain});}
                else check(!f.right_pixels.empty() && right_pixel==f.right_pixels.back(),"heartbeat retains exact right-eye pixels");
            }
            if(info->layerCount>1 && !f.extra_projection) {
                auto* quad=reinterpret_cast<const XrCompositionLayerQuad*>(info->layers[1]);
                check(quad->type==XR_TYPE_COMPOSITION_LAYER_QUAD,"owned overlay metadata");
                overlay_color=f.read_pixel(f.chains.at(quad->subImage.swapchain));has_overlay=true;
            }
        }
        if(f.inspect_layers)f.inspect_layers(info);
        std::array<float,2> panels{};unsigned panel_count{};
        for(unsigned i=0;i<info->layerCount;++i)if(info->layers[i]&&info->layers[i]->type==XR_TYPE_COMPOSITION_LAYER_QUAD) {
            if(panel_count<2)panels[panel_count]=reinterpret_cast<const XrCompositionLayerQuad*>(info->layers[i])->pose.position.x;
            ++panel_count;
        }
        if(panel_count==2){std::scoped_lock lock(f.mutex);f.panel_positions.push_back(panels);}
        if(replay) {
            check(color==f.pixels.back() && position==f.positions.back(),"heartbeat retains exact last native pixels and pose");
            ++f.replayed_ends;f.changed.notify_all();return XR_SUCCESS;
        }
        f.previous_end_layers=info->layers;
        {std::scoped_lock lock(f.mutex);f.pixels.push_back(color);if(has_overlay)f.overlay_pixels.push_back(overlay_color);f.positions.push_back(position);f.handoffs.push_back(start);f.native_wait_to_end.push_back(start-f.wait_return);f.director_policies.push_back(f.transport?f.transport->director_enabled():true);f.targets.push_back(info->displayTime);++f.real_ends;}
        f.changed.notify_all();
        if(f.refuse_end_call && f.real_ends>=f.refuse_end_call && f.real_ends<f.refuse_end_call+f.refuse_end_count)
            return f.refused_end_result;
        return f.fail_end?XR_ERROR_RUNTIME_FAILURE:XR_SUCCESS;
    }
    static XrResult XRAPI_CALL create(XrSession,const XrSwapchainCreateInfo* info,XrSwapchain* output) {
        auto& f=*current;if(f.create_callback)f.create_callback();
        if(f.chains.size()>=f.native_chain_limit)return XR_ERROR_LIMIT_REACHED;
        *output=reinterpret_cast<XrSwapchain>(f.next_handle++);auto& chain=f.chains[*output];
        chain.static_image=(info->createFlags&XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT)!=0;
        const bool depth=(info->usageFlags&XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)!=0;
        chain.state=depth?D3D12_RESOURCE_STATE_DEPTH_WRITE:D3D12_RESOURCE_STATE_RENDER_TARGET;
        for(unsigned i=0;i<f.native_image_count;++i)if(f.native12) {
            D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;desc.Width=info->width;desc.Height=info->height;desc.DepthOrArraySize=static_cast<UINT16>(info->arraySize);desc.MipLevels=static_cast<UINT16>(f.native_force_single_mip?1u:std::max(1u,info->mipCount));desc.Format=static_cast<DXGI_FORMAT>(info->format);desc.SampleDesc.Count=1;desc.Flags=depth?D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL:D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;ComPtr<ID3D12Resource> texture;
            ok(f.device12->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,chain.state,nullptr,IID_PPV_ARGS(&texture)),"fake runtime real D12 image");chain.d12.push_back(std::move(texture));
        } else {
            D3D11_TEXTURE2D_DESC desc{};desc.Width=info->width;desc.Height=info->height;desc.ArraySize=info->arraySize;desc.MipLevels=f.native_force_single_mip?1u:std::max(1u,info->mipCount);desc.Format=static_cast<DXGI_FORMAT>(info->format);desc.SampleDesc.Count=1;desc.Usage=D3D11_USAGE_DEFAULT;desc.BindFlags=depth?(D3D11_BIND_DEPTH_STENCIL|((info->usageFlags&XR_SWAPCHAIN_USAGE_SAMPLED_BIT)?D3D11_BIND_SHADER_RESOURCE:0U)):(D3D11_BIND_RENDER_TARGET|D3D11_BIND_SHADER_RESOURCE);ComPtr<ID3D11Texture2D> texture;ok(f.device11->CreateTexture2D(&desc,nullptr,&texture),"fake runtime real D11 image");chain.d11.push_back(std::move(texture));
        }
        return XR_SUCCESS;
    }
    static XrResult XRAPI_CALL destroy(XrSwapchain handle){current->chains.erase(handle);return XR_SUCCESS;}
    static XrResult XRAPI_CALL enumerate(XrSwapchain handle,std::uint32_t capacity,std::uint32_t* count,XrSwapchainImageBaseHeader* images) {
        auto& f=*current;auto& chain=f.chains.at(handle);*count=static_cast<unsigned>(f.native12?chain.d12.size():chain.d11.size());if(!capacity)return XR_SUCCESS;if(capacity<*count)return XR_ERROR_SIZE_INSUFFICIENT;
        for(unsigned i=0;i<*count;++i)if(f.native12)reinterpret_cast<XrSwapchainImageD3D12KHR*>(images)[i].texture=chain.d12[i].Get();else reinterpret_cast<XrSwapchainImageD3D11KHR*>(images)[i].texture=chain.d11[i].Get();return XR_SUCCESS;
    }
    static XrResult XRAPI_CALL acquire(XrSwapchain h,const XrSwapchainImageAcquireInfo*,std::uint32_t* index){auto& f=*current;auto& c=f.chains.at(h);check(!c.owned,"physical image ownership");check(!c.static_image || !c.acquisitions,"static physical image can be acquired only once");++c.acquisitions;c.acquired=f.reuse_current_real_image?c.released:(c.released+1)%static_cast<unsigned>(f.native12?c.d12.size():c.d11.size());c.owned=true;c.waited=false;*index=c.acquired;++f.real_acquires;return XR_SUCCESS;}
    static XrResult XRAPI_CALL wait_image(XrSwapchain h,const XrSwapchainImageWaitInfo*){auto& f=*current;auto& c=f.chains.at(h);check(c.owned,"physical wait after acquire");if(const auto delay=f.slow_image_wait_ms.load()){LARGE_INTEGER due{};due.QuadPart=-delay*10'000LL;check(f.preparation_timer && SetWaitableTimer(f.preparation_timer,&due,0,nullptr,nullptr,FALSE),"precise preparation delay");check(WaitForSingleObject(f.preparation_timer,1000)==WAIT_OBJECT_0,"preparation delay completed");}c.waited=true;if(f.image_wait_callback)f.image_wait_callback(h,c.acquired);return XR_SUCCESS;}
    static XrResult XRAPI_CALL release(XrSwapchain h,const XrSwapchainImageReleaseInfo*){auto& c=current->chains.at(h);check(c.owned && c.waited,"physical release after wait");c.released=c.acquired;c.owned=false;++current->native_releases;return XR_SUCCESS;}
    static XrResult XRAPI_CALL to_qpc(XrInstance,XrTime t,LARGE_INTEGER* q){LARGE_INTEGER f{};QueryPerformanceFrequency(&f);const auto n=t-epoch;q->QuadPart=n/1'000'000'000LL*f.QuadPart+n%1'000'000'000LL*f.QuadPart/1'000'000'000LL;return XR_SUCCESS;}
    XrSwapchain make_chain(bool static_image=false,unsigned private_images=3,ID3D12Device* output_owner=nullptr) {
        XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};info.createFlags=static_image?XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT:0;info.format=DXGI_FORMAT_R8G8B8A8_UNORM;info.width=info.height=info.arraySize=info.faceCount=info.mipCount=info.sampleCount=1;info.usageFlags=XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT|XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        XrSwapchain handle{};xr_ok(transport->create_swapchain(&info,&handle,D3D12_RESOURCE_STATE_RENDER_TARGET,private_images,XR_NULL_HANDLE,output_owner),"private swapchain creation");return handle;
    }
    void write(XrSwapchain handle,unsigned value) {
        unsigned index{};XrSwapchainImageAcquireInfo acquire_info{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};XrSwapchainImageWaitInfo wait_info{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};wait_info.timeout=XR_INFINITE_DURATION;
        xr_ok(transport->acquire_image(handle,&acquire_info,&index),"private acquire");xr_ok(transport->wait_image(handle,&wait_info),"private wait");
        {std::scoped_lock lock(gpu);float color[]={value/255.0F,0,0,1};unsigned count{};
        if(native12) {
            std::array<XrSwapchainImageD3D12KHR,3> images;for(auto& image:images)image={XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR};xr_ok(transport->enumerate_images(handle,3,&count,reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data())),"enumerate private D12");
            for(auto& [native,c]:chains)for(auto& real:c.d12)check(images[index].texture!=real.Get(),"producer never writes real XR image");
            ComPtr<ID3D12DescriptorHeap> heap;D3D12_DESCRIPTOR_HEAP_DESC desc{};desc.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;desc.NumDescriptors=1;ok(device12->CreateDescriptorHeap(&desc,IID_PPV_ARGS(&heap)),"RTV heap");device12->CreateRenderTargetView(images[index].texture,nullptr,heap->GetCPUDescriptorHandleForHeapStart());
            commands([&](ID3D12GraphicsCommandList* list){list->ClearRenderTargetView(heap->GetCPUDescriptorHandleForHeapStart(),color,0,nullptr);});
        } else {
            std::array<XrSwapchainImageD3D11KHR,3> images;for(auto& image:images)image={XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR};xr_ok(transport->enumerate_images(handle,3,&count,reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data())),"enumerate private D11");for(auto& [native,c]:chains)for(auto& real:c.d11)check(images[index].texture!=real.Get(),"D11 producer private");ComPtr<ID3D11RenderTargetView> rtv;ok((source_device11?source_device11.Get():device11.Get())->CreateRenderTargetView(images[index].texture,nullptr,&rtv),"D11 RTV");(source_context11?source_context11.Get():context.Get())->ClearRenderTargetView(rtv.Get(),color);
        }
        }
        XrSwapchainImageReleaseInfo release_info{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};xr_ok(release_callback?release_callback(handle,index):transport->release_image(handle,&release_info),"private release");
    }
    void begin_virtual(){XrFrameState state{XR_TYPE_FRAME_STATE};xr_ok(transport->wait_frame(nullptr,&state),"virtual wait");check(state.predictedDisplayPeriod==period,"physical period despite throttled runtime prediction");xr_ok(transport->begin_frame(nullptr),"virtual begin");}
    XrResult submit(XrSwapchain handle,float identity,XrSwapchain overlay=XR_NULL_HANDLE,
        const std::shared_ptr<xrfg::InterfaceDeliveryReceipt>& delivery={}) {
        XrCompositionLayerProjectionView view{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};view.pose.orientation.w=1;view.pose.position.x=identity;view.subImage.swapchain=handle;view.subImage.imageRect.extent={1,1};
        XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};projection.space=reinterpret_cast<XrSpace>(9);projection.viewCount=1;projection.views=&view;
        XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};quad.space=reinterpret_cast<XrSpace>(9);quad.pose.orientation.w=1;quad.size={1,1};quad.subImage.swapchain=overlay;quad.subImage.imageRect.extent={1,1};
        std::array<const XrCompositionLayerBaseHeader*,2> layers={reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection),reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad)};
        XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};info.displayTime=epoch+ns();info.layerCount=overlay?2:1;info.layers=layers.data();info.environmentBlendMode=XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        auto result=transport->end_frame(&info,delivery);view.pose.position.x=-999;view.subImage.swapchain=XR_NULL_HANDLE;return result;
    }
    void unblock(){{std::scoped_lock lock(mutex);block_end=false;}changed.notify_all();}
    void wait_entered(){std::unique_lock lock(mutex);check(changed.wait_for(lock,3s,[&]{return end_entered.load();}),"consumer reached blocked real EndFrame");}
    void wait_count(unsigned count){std::unique_lock lock(mutex);check(changed.wait_for(lock,4s,[&]{return real_ends>=count;}),"consumer delivered all accepted outputs");}
};
void fixture_gpu_completion_proof() {
    Fixture f(true);f.unblock();ok(f.queue->Wait(f.gate.Get(),1),"hold fixture GPU commands");
    check(SetEvent(f.event)!=0,"inject an already-signaled completion event");
    auto waiting=std::async(std::launch::async,[&]{f.commands([](ID3D12GraphicsCommandList*){});});
    check(waiting.wait_for(20ms)==std::future_status::timeout,"a stale event cannot retire the fixture command allocator before its actual fence");
    ok(f.gate->Signal(1),"release held fixture GPU work");waiting.get();
    std::puts("Fixture GPU allocator retirement requires actual fence completion PASS");
}
void live_framework_bypass(bool d12) {
    Fixture f(d12);f.throttled=false;f.unblock();auto chain=f.make_chain();
    const auto original=f.transport;
    unsigned identity{};
    auto batch=[&](unsigned count) {
        for(unsigned i=0;i<count;++i) {
            ++identity;f.write(chain,identity*8);f.begin_virtual();
            xr_ok(f.submit(chain,float(identity)),"live bypass ordered packet accepted");
        }
        f.wait_count(identity);xr_ok(f.transport->drain(),"policy batch fully delivered");
    };
    xr_ok(f.transport->set_director_enabled(false),"enter framework bypass on running session");
    check(!f.transport->director_enabled(),"bypass is effective immediately after drain");
    batch(8);
    auto shortest=period;
    for(unsigned i=1;i<8;++i)shortest=std::min(shortest,f.handoffs[i]-f.handoffs[i-1]);
    check(shortest<period/2,"unpaced fake runtime receives bypass frames without a director refresh floor");
    xr_ok(f.transport->set_director_enabled(true),"reenable director without recreating transport");
    batch(4);
    for(unsigned i=9;i<12;++i)
        check(f.handoffs[i]-f.handoffs[i-1]>=period,"director cadence restored after bypass");
    xr_ok(f.transport->set_director_enabled(false),"return to framework without carrying director delay");
    batch(8);
    f.transport->stop();xr_ok(f.transport->start(),"restart the same bypass endpoint");
    check(!f.transport->director_enabled(),"bypass policy survives endpoint restart");batch(2);
    check(f.transport==original && f.chains.size()==1,"live policy changes preserve handles, binding and allocation count");
    for(unsigned i=0;i<identity;++i)check(f.positions[i]==float(i+1) && f.pixels[i]==(i+1)*8,"all modes preserve exact FIFO scene and GPU pixel identity");
    xr_ok(f.transport->destroy_swapchain(chain),"retire live bypass chain");
    std::puts(d12?"D12 Framework bypass, restored cadence and live roundtrip PASS":"D11 Framework bypass, restored cadence and live roundtrip PASS");
}
void bypass_policy_drain() {
    Fixture f(true);auto chain=f.make_chain();
    f.write(chain,40);f.begin_virtual();xr_ok(f.submit(chain,1),"old director frame accepted");f.wait_entered();
    auto changing=std::async(std::launch::async,[&]{return f.transport->set_director_enabled(false);});
    check(changing.wait_for(20ms)==std::future_status::timeout && f.transport->director_enabled(),"live change waits for old native End and retains its policy");
    f.unblock();xr_ok(changing.get(),"bypass enters after old frame completes");
    check(!f.transport->director_enabled() && f.positions==std::vector<float>{1},"no old output discarded during transition");
    f.write(chain,80);f.begin_virtual();xr_ok(f.submit(chain,2),"first bypass packet after transition");f.wait_count(2);xr_ok(f.transport->drain(),"bypass transition drain");
    check(f.pixels==std::vector<unsigned>({40,80}),"transition preserves real target ownership and pixels");
    xr_ok(f.transport->destroy_swapchain(chain),"destroy transition chain");
}
void ownership(bool d12) {
    Fixture f(d12);auto chain=f.make_chain();
    for(unsigned n=1;n<=3;++n){f.write(chain,n*40);f.begin_virtual();xr_ok(f.submit(chain,static_cast<float>(n)),"End returns success without real delivery");if(n==1)f.wait_entered();}
    check(f.real_ends==0,"three accepted while real EndFrame remains blocked");
    f.begin_virtual();auto blocked=std::async(std::launch::async,[&]{return f.submit(chain,4);});
    check(blocked.wait_for(70ms)==std::future_status::timeout,"full private FIFO backpressures EndFrame");
    f.unblock();check(blocked.wait_for(3s)==std::future_status::ready,"slot retirement wakes producer");xr_ok(blocked.get(),"fourth accepted");f.wait_count(4);xr_ok(f.transport->drain(),"drain");
    const std::vector<unsigned> expected{40,80,120,120};check(f.pixels==expected,"FIFO pixels survive producer advance without overwrite");check(f.positions==std::vector<float>({1,2,3,4}),"projection metadata copied before producer stack mutation");
    for(unsigned i=1;i<4;++i){check(f.handoffs[i]-f.handoffs[i-1]>=period,"strict one physical refresh between real handoffs including long End");check(f.targets[i]>f.targets[i-1],"monotonic runtime target across variable horizon");}
    check(f.discarded_clocks>0,"long held End must renew its expired overlapped native clock without losing content");
    check(f.real_acquires>=3 && f.real_acquires<=4,"private immutable repeat may share the prepared real image; no producer acquisition");xr_ok(f.transport->destroy_swapchain(chain),"destroy drained image");
    std::printf("%s private End handoff, bounded FIFO/backpressure, immutable pixels/metadata, physical cadence and XR/QPC target PASS\n",d12?"D3D12":"D3D11");
}
void copied_source_reuse(bool d12) {
    Fixture f(d12);auto chain=f.make_chain(false,1);
    f.write(chain,40);f.begin_virtual();xr_ok(f.submit(chain,1),"single-source first packet accepted");f.wait_entered();
    std::promise<void> prepared;auto second_prepared=prepared.get_future();
    f.prepared_callback=[&](std::uint64_t sequence){if(sequence==2)prepared.set_value();};
    // Native End remains blocked. Only completed source-copy reads may end now;
    // the FIFO credit, real image and chain must remain protected until End.
    auto writer=std::async(std::launch::async,[&]{f.write(chain,80);});
    check(writer.wait_for(250ms)==std::future_status::ready,"completed copy frees single producer image before blocked native End");writer.get();
    check(f.real_ends==0,"source reuse must not fake native completion");
    f.begin_virtual();xr_ok(f.submit(chain,2),"rewritten single source accepted");
    check(second_prepared.wait_for(3s)==std::future_status::ready,"rewritten generation copied while older native End blocked");
    check(f.real_acquires==2 && f.chains.size()==1,"rewritten source needs a new real image, not an extra swapchain or stale prepared target");
    auto destroyed=std::async(std::launch::async,[&]{return f.transport->destroy_swapchain(chain);});
    check(destroyed.wait_for(50ms)==std::future_status::timeout,"source copy completion does not permit destroying in-flight real chain");
    f.unblock();f.wait_count(2);xr_ok(f.transport->drain(),"single-source packets drain");
    check(destroyed.wait_for(3s)==std::future_status::ready,"last native consumer permits chain destruction");xr_ok(destroyed.get(),"destroy protected chain");
    check(f.pixels==std::vector<unsigned>({40,80}),"source rewrite preserves old copied pixels and publishes new generation");
    check(f.positions==std::vector<float>({1,2}),"source reuse keeps per-packet metadata");
    std::printf("%s completed-copy source reuse, generation isolation and native chain lifetime PASS\n",d12?"D3D12":"D3D11");
}
void luke_acquire_ahead(bool d12) {
    Fixture f(d12);auto chain=f.make_chain();
    std::promise<void> entered,release;auto seen=entered.get_future();auto gate=release.get_future();
    f.preparation_callback=[&](std::uint64_t sequence){if(sequence==1){entered.set_value();gate.wait();}};
    f.write(chain,40);f.begin_virtual();xr_ok(f.submit(chain,1),"Luke first released frame");
    check(seen.wait_for(3s)==std::future_status::ready,"hold first source read before copy");
    f.write(chain,80);f.begin_virtual();xr_ok(f.submit(chain,2),"Luke second released frame");
    f.write(chain,120); // index2 is released; indices0/1 still have source readers.
    auto next=std::async(std::launch::async,[&]{unsigned index{};xr_ok(f.transport->acquire_image(chain,nullptr,&index),"Luke acquire next before End");return index;});
    const auto pressure=next.wait_for(50ms);
    release.set_value();f.wait_entered();
    check(next.wait_for(3s)==std::future_status::ready,"completed older copy makes next producer target available");const auto acquired=next.get();
    f.begin_virtual();xr_ok(f.submit(chain,3),"Luke release/acquire-next/End must retain the released image under copy pressure");
    check(pressure==std::future_status::timeout && acquired!=2,"next target must wait for an older image, not reacquire the latest release");
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};wait.timeout=XR_INFINITE_DURATION;
    xr_ok(f.transport->wait_image(chain,&wait),"wait next producer image");xr_ok(f.transport->release_image(chain,nullptr),"release next producer image after current End");
    f.unblock();f.wait_count(3);xr_ok(f.transport->drain(),"Luke acquire-ahead drain");
    check(f.pixels==std::vector<unsigned>({40,80,120}),"acquire-ahead must preserve every original released image");
    check(f.positions==std::vector<float>({1,2,3}) && f.chains.size()==1,"Luke startup keeps metadata and unchanged swapchain budget");
    xr_ok(f.transport->destroy_swapchain(chain),"destroy Luke startup chain");
    std::printf("%s Luke released-image protection, next acquisition under source pressure, End success and exact FIFO pixels PASS\n",d12?"D3D12":"D3D11");
}
void acquired_capacity(bool d12) {
    Fixture f(d12);auto chain=f.make_chain();unsigned indices[3]{};
    for(auto& index:indices)xr_ok(f.transport->acquire_image(chain,nullptr,&index),"multiple outstanding acquisitions before release");
    unsigned extra{};check(f.transport->acquire_image(chain,nullptr,&extra)==XR_ERROR_CALL_ORDER_INVALID,"fully acquired chain must fail rather than wait indefinitely");
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};wait.timeout=XR_INFINITE_DURATION;
    xr_ok(f.transport->wait_image(chain,&wait),"oldest acquired wait");xr_ok(f.transport->release_image(chain,nullptr),"oldest acquired release");
    check(f.transport->acquire_image(chain,nullptr,&extra)==XR_ERROR_CALL_ORDER_INVALID,"only latest release plus caller-owned images cannot cause an indefinite wait");
    for(unsigned n=0;n<2;++n){xr_ok(f.transport->wait_image(chain,&wait),"remaining acquired wait");xr_ok(f.transport->release_image(chain,nullptr),"remaining acquired release");}
    xr_ok(f.transport->acquire_image(chain,nullptr,&extra),"releasing another image permits producer reuse");
    check(extra!=indices[2],"latest release remains reserved for End");
    xr_ok(f.transport->wait_image(chain,&wait),"last acquired wait");xr_ok(f.transport->release_image(chain,nullptr),"last acquired release");
    xr_ok(f.transport->destroy_swapchain(chain),"destroy no-frame acquisition test");
    std::printf("%s multi-acquire capacity and bounded exhaustion without a latest-release alias PASS\n",d12?"D3D12":"D3D11");
}
void stop_wakeup() {
    Fixture f(true);auto chain=f.make_chain();f.write(chain,90);
    for(int n=0;n<3;++n){f.begin_virtual();xr_ok(f.submit(chain,n),"accept held image");if(!n)f.wait_entered();}
    f.begin_virtual();auto pending=std::async(std::launch::async,[&]{return f.submit(chain,4);});check(pending.wait_for(50ms)==std::future_status::timeout,"stop test full");
    auto stopped=std::async(std::launch::async,[&]{f.transport->stop();});
    check(pending.wait_for(2s)==std::future_status::ready,"stop wakes blocked End before runtime returns");check(pending.get()==XR_ERROR_SESSION_NOT_RUNNING,"stopped producer receives real state");f.unblock();check(stopped.wait_for(3s)==std::future_status::ready,"consumer stop joins");stopped.get();
    std::puts("Stop wakes full producer, joins consumer and retires GPU reads PASS");
}
void failure_wakeup() {
    Fixture f(true);auto chain=f.make_chain();f.write(chain,90);
    for(int n=0;n<3;++n){f.begin_virtual();xr_ok(f.submit(chain,n),"failure test accept");if(!n)f.wait_entered();}
    f.begin_virtual();auto pending=std::async(std::launch::async,[&]{return f.submit(chain,4);});check(pending.wait_for(50ms)==std::future_status::timeout,"failure test full");
    f.fail_end=true;f.unblock();check(pending.wait_for(3s)==std::future_status::ready,"runtime failure wakes blocked producer");check(pending.get()==XR_ERROR_RUNTIME_FAILURE,"runtime error propagated, no fabricated success after failure");
    const auto diag=f.transport->last_failure();
    check(diag.result==XR_ERROR_RUNTIME_FAILURE,"last_failure exposes exact XrResult");
    std::puts("Runtime failure propagation and cancellation PASS");
}
// V417 in the consumer: one frame refused for its contents (OpenComposite's
// skybox quad, Green Hell VR) must not end the session on any delivery path.
void content_refusal(bool directed,unsigned refusals) {
    Fixture f(true);f.throttled=false;f.allow_expired_end=true;f.unblock();f.refuse_end_call=3;f.refuse_end_count=refusals;auto chain=f.make_chain();
    if(!native_contract_fixture_mode || native_director_only_fixture_mode)
        xr_ok(f.transport->set_director_enabled(directed),"choose the delivery path");
    const unsigned frames=refusals+7;
    for(unsigned n=1;n<=frames;++n) {
        f.write(chain,n*8);f.begin_virtual();
        xr_ok(f.submit(chain,float(n)),"frames around refused ones are accepted");
    }
    f.wait_count(frames);xr_ok(f.transport->drain(),"refused frames do not stop delivery");
    f.write(chain,8);f.begin_virtual();xr_ok(f.submit(chain,1.f),"the session runs on after the refusals");
    f.wait_count(frames+1);
    std::printf("Content refusal keeps the session: contract=%d director_only=%d directed=%d refusals=%u PASS\n",
        native_contract_fixture_mode,native_director_only_fixture_mode,directed,refusals);
}
// A refusal that never ends is a fault: it must fail the session, at the limit.
void content_refusal_limit(bool directed) {
    Fixture f(true);f.throttled=false;f.allow_expired_end=true;f.unblock();f.refuse_end_call=3;f.refuse_end_count=1000000;auto chain=f.make_chain();
    if(!native_contract_fixture_mode || native_director_only_fixture_mode)
        xr_ok(f.transport->set_director_enabled(directed),"choose the delivery path");
    f.write(chain,8);
    XrResult result=XR_SUCCESS;
    const auto limit=xrfg::kPrivateRefusedFrameLimit;
    for(unsigned n=1;n<=limit+64 && XR_SUCCEEDED(result);++n) {
        XrFrameState state{XR_TYPE_FRAME_STATE};
        result=f.transport->wait_frame(nullptr,&state);
        if(XR_SUCCEEDED(result))result=f.transport->begin_frame(nullptr);
        if(XR_SUCCEEDED(result))result=f.submit(chain,float(n));
    }
    check(result==XR_ERROR_SWAPCHAIN_RECT_INVALID,"a permanent refusal fails the session with its own error");
    check(f.real_ends==limit+2,"the session fails on the limit's refusal, not before and not after");
    std::printf("Content refusal limit: contract=%d director_only=%d directed=%d PASS\n",
        native_contract_fixture_mode,native_director_only_fixture_mode,directed);
}
void invalid_rect_layer_dropped() {
    Fixture f(true);f.throttled=false;f.allow_expired_end=true;f.allow_quad_only=true;f.unblock();
    auto quad_chain=f.make_chain();auto proj_chain=f.make_chain();
    f.write(proj_chain,42);
    unsigned inspected{};
    f.inspect_layers=[&](const XrFrameEndInfo* info) {
        check(info && info->layerCount==1 && info->layers[0] &&
            info->layers[0]->type==XR_TYPE_COMPOSITION_LAYER_QUAD,
            "invalid-rect projection layer is dropped while valid quad survives");
        ++inspected;
    };
    const unsigned frames=xrfg::kPrivateRefusedFrameLimit+8;
    for(unsigned n=1;n<=frames;++n) {
        f.write(quad_chain,(n%127)+1);
        XrFrameState state{XR_TYPE_FRAME_STATE};
        xr_ok(f.transport->wait_frame(nullptr,&state),"wait succeeds while dropping invalid-rect layers");
        xr_ok(f.transport->begin_frame(nullptr),"begin succeeds while dropping invalid-rect layers");
        XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
        quad.space=reinterpret_cast<XrSpace>(9);quad.pose.orientation.w=1;quad.size={1,1};
        quad.subImage.swapchain=quad_chain;quad.subImage.imageRect.extent={1,1};
        XrCompositionLayerProjectionView view{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        view.pose.orientation.w=1;view.subImage.swapchain=proj_chain;view.subImage.imageRect.extent={0,0};
        XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        projection.space=reinterpret_cast<XrSpace>(9);projection.viewCount=1;projection.views=&view;
        std::array<const XrCompositionLayerBaseHeader*,2> layers={
            reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad),
            reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection)};
        XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
        info.displayTime=epoch+ns();info.layerCount=2;info.layers=layers.data();
        info.environmentBlendMode=XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        xr_ok(f.transport->end_frame(&info),"end succeeds with invalid-rect projection dropped");
    }
    f.wait_count(frames);xr_ok(f.transport->drain(),"drain succeeds after dropping invalid-rect layers");
    check(inspected==frames,"every frame delivered the valid quad without latching a refusal");
    std::puts("Invalid-rect projection layer dropped without latching session error PASS");
}
void content_refusal_paths() {
    invalid_rect_layer_dropped();
    const auto run=[](bool directed) {
        content_refusal(directed,1);content_refusal(directed,xrfg::kPrivateRefusedFrameLimit-1);content_refusal_limit(directed);
    };
    for(bool directed:{false,true})run(directed);
    native_contract_fixture_mode=true;run(false);
    native_adaptive_wait_fixture_mode=true;native_director_only_fixture_mode=true;
    run(true);
    native_contract_fixture_mode=native_adaptive_wait_fixture_mode=native_director_only_fixture_mode=false;
}
void pending_gpu() {
    Fixture f(true);f.unblock();auto chain=f.make_chain();f.write(chain,77);
    ok(f.queue->Wait(f.gate.Get(),1),"independently hold producer GPU");f.begin_virtual();
    xr_ok(f.submit(chain,1),"accept while producer GPU is pending");std::this_thread::sleep_for(20ms);
    check(f.real_ends==0 && f.real_acquires==0,"no image write/content delivery before source GPU completion; runtime clock may overlap preparation");
    ok(f.gate->Signal(1),"release GPU independently of XR");f.wait_count(1);xr_ok(f.transport->drain(),"GPU pending drain");check(f.pixels==std::vector<unsigned>{77},"pending frame retains actual source");
    f.transport->stop();check(!f.cycle_waited && !f.cycle_begun,"stop closes the real frame cycle");
    xr_ok(f.transport->start(),"restart same session endpoint");f.begin_virtual();xr_ok(f.submit(chain,2),"same endpoint works after restart");f.wait_count(2);xr_ok(f.transport->drain(),"restart drain");
    std::puts("Private End returns before GPU readiness; real consumer waits exact fence; session restart PASS");
}
void preparation_overlap(bool d12) {
    Fixture f(d12);f.unblock();f.throttled=false;
    f.slow_image_wait_ms=4;
    auto chain=f.make_chain();
    // The runtime reports an available image only after4ms. That preparation
    // must fit INSIDE the refresh interval, not be added after a full interval.
    for(unsigned i=1;i<=8;++i){f.write(chain,i*25);f.begin_virtual();xr_ok(f.submit(chain,float(i)),"accept paced packet");}
    f.wait_count(8);xr_ok(f.transport->drain(),"paced FIFO drain");
    check(f.pixels==std::vector<unsigned>({25,50,75,100,125,150,175,200}),"paced delivery preserves every FIFO image");
    for(unsigned i=1;i<f.handoffs.size();++i) {
        const auto interval=f.handoffs[i]-f.handoffs[i-1];
        if(interval<period)std::fprintf(stderr,"%s overlap handoff%u interval%lldns, required%lldns\n",d12?"D3D12":"D3D11",i,static_cast<long long>(interval),static_cast<long long>(period));
        check(interval>=period,"fresh prediction keeps physical refresh minimum");
    }
    const auto average=(f.handoffs.back()-f.handoffs.front())/(f.handoffs.size()-1);
    std::fprintf(stderr,"%s overlap measured interval%.3fms\n",d12?"D3D12":"D3D11",average/1e6);
    check(average<period+3'000'000,"refresh pacing must include preparation instead of adding it to every interval");
    std::printf("%s4ms preparation inside refresh, mean interval%.3fms; raw runtime time/Begin-before-copy/FIFO PASS\n",d12?"D3D12":"D3D11",average/1e6);
}
void future_work_dependency(bool split) {
    Fixture f(true,split);f.unblock();auto chain=f.make_chain();f.write(chain,77);
    std::promise<void> queued;auto observed=queued.get_future();
    f.after_head_ready=[&]{ok(f.queue->Wait(f.gate.Get(),1),"later unrelated producer work");queued.set_value();};
    f.begin_virtual();xr_ok(f.submit(chain,1),"accept completed head before later producer dependency");
    check(observed.wait_for(3s)==std::future_status::ready,"consumer observed exact head completion");
    {std::unique_lock lock(f.mutex);f.changed.wait_for(lock,50ms,[&]{return f.real_ends.load()>0;});}
    const bool independent=f.real_ends.load()>0;
    ok(f.gate->Signal(1),"release later work for safe fixture cleanup");f.wait_count(1);xr_ok(f.transport->drain(),"future dependency drain");
    check(independent==split,"only the split queue must deliver the ready head while later producer work is blocked");
    check(f.pixels==std::vector<unsigned>{77},"independent delivery preserves the exact completed image");
    std::printf("Ready-head future dependency: split=%d independent=%d PASS\n",split,independent);
}
void cadence_precision(bool d12) {
    Fixture f(d12);f.unblock();f.throttled=false;f.slow_image_wait_ms=4;
    auto chain=f.make_chain();
    for(unsigned n=1;n<=48;++n){f.write(chain,n*4);f.begin_virtual();xr_ok(f.submit(chain,float(n)),"precision cadence packet");}
    f.wait_count(48);xr_ok(f.transport->drain(),"precision cadence drain");
    const auto average=(f.handoffs.back()-f.handoffs.front())/(f.handoffs.size()-1);
    for(unsigned n=1;n<f.handoffs.size();++n)check(f.handoffs[n]-f.handoffs[n-1]>=period,"precision must never send before a physical interval");
    std::fprintf(stderr,"%s precision mean interval%.6fms (%.3ffps)\n",d12?"D3D12":"D3D11",average/1e6,1e9/average);
    check(average<period+250'000,"timer overshoot must not impose a common sub-refresh FPS ceiling");
    check(f.pixels.size()==48 && f.pixels.front()==4 && f.pixels.back()==192,"precision wait preserves FIFO images");
}
void preparation_independence(bool d12) {
    Fixture f(d12);f.unblock();f.throttled=false;
    f.slow_frame_wait_ms=5;f.slow_image_wait_ms=8;
    auto chain=f.make_chain();
    for(unsigned n=1;n<=24;++n){f.write(chain,n*8);f.begin_virtual();xr_ok(f.submit(chain,float(n)),"parallel preparation input");}
    f.wait_count(24);xr_ok(f.transport->drain(),"parallel preparation drain");
    const auto average=(f.handoffs.back()-f.handoffs.front())/(f.handoffs.size()-1);
    std::fprintf(stderr,"%s independent preparation measured%.6fms\n",d12?"D3D12":"D3D11",average/1e6);
    check(f.preparation_thread && f.delivery_thread && f.preparation_thread!=f.delivery_thread,"GPU preparation must not execute on the delivery thread");
    for(unsigned n=1;n<f.handoffs.size();++n)check(f.handoffs[n]-f.handoffs[n-1]>=period,"independent preparer cannot cause a short output interval");
    check(average<period+1'000'000,"5ms runtime wait and8ms preparation must overlap, not add to13ms per frame");
    check(f.pixels.size()==24 && f.pixels.front()==8 && f.pixels.back()==192,"independent delivery retains every accepted image");
    std::printf("%s independent5ms runtime+8ms preparation, interval%.3fms PASS\n",d12?"D3D12":"D3D11",average/1e6);
}
void stalled_preparer() {
    Fixture f(true);f.unblock();auto a=f.make_chain(),b=f.make_chain(),c=f.make_chain();
    std::promise<void> entered,release;auto seen=entered.get_future();auto gate=release.get_future();
    f.preparation_callback=[&](std::uint64_t seq){if(seq==3){entered.set_value();gate.wait();}};
    for(auto h:{a,b,c}){f.write(h,unsigned(h==a?40:h==b?80:120));f.begin_virtual();xr_ok(f.submit(h,1),"independent-chain input");}
    check(seen.wait_for(3s)==std::future_status::ready,"third preparation held independently");
    f.wait_count(2);check(f.real_ends==2,"ready outputs must be delivered while later preparation is blocked");
    release.set_value();f.wait_count(3);xr_ok(f.transport->drain(),"stalled preparation drain");
    check(f.pixels==std::vector<unsigned>({40,80,120}),"late third frame must not overwrite/drop the earlier pair");
    std::puts("Delivery consumes ready pair while third preparation is blocked PASS");
}
void unchanged_overlay() {
    Fixture f(true);auto a=f.make_chain(),b=f.make_chain(),overlay=f.make_chain();
    f.write(overlay,33);f.write(a,40);f.begin_virtual();xr_ok(f.submit(a,1,overlay),"first overlay frame");f.wait_entered();
    std::promise<void> ready;auto seen=ready.get_future();f.prepared_callback=[&](std::uint64_t seq){if(seq==2)ready.set_value();};
    f.write(b,80);f.begin_virtual();xr_ok(f.submit(b,2,overlay),"second unchanged-overlay frame");
    check(seen.wait_for(3s)==std::future_status::ready,"unchanged overlay permits the next image to finish preparation before prior End returns");
    check(f.real_acquires==3,"second frame reuses the same immutable overlay contents without an additional XR chain/copy");
    f.unblock();f.wait_count(2);xr_ok(f.transport->drain(),"unchanged overlay drain");
    check(f.pixels==std::vector<unsigned>({40,80}),"shared overlay must not replace either scene image");
    std::puts("Immutable overlay sharing preserves lookahead without extra swapchains PASS");
}
void same_chain_lookahead(bool d12) {
    Fixture f(d12);auto chain=f.make_chain();
    f.write(chain,40);f.begin_virtual();xr_ok(f.submit(chain,1),"first same-chain input");f.wait_entered();
    const auto previous=f.chains.at(chain).released;
    std::promise<void> ready;auto seen=ready.get_future();
    f.prepared_callback=[&](std::uint64_t seq){if(seq==2)ready.set_value();};
    f.write(chain,80);f.begin_virtual();xr_ok(f.submit(chain,2),"next same-chain input");
    check(seen.wait_for(3s)==std::future_status::ready,"next real image must finish GPU preparation while prior same-chain EndFrame is blocked");
    auto& real=f.chains.at(chain);
    check(f.real_acquires==2 && real.owned && real.waited,"exactly one next real target stays acquired/waited");
    check(real.released==previous && real.acquired!=previous,"copying ahead must not release/replace the previous EndFrame image");
    check(f.chains.size()==1,"lookahead allocates no extra real swapchain");
    f.unblock();f.wait_count(2);xr_ok(f.transport->drain(),"same-chain lookahead drain");
    check(f.pixels==std::vector<unsigned>({40,80}),"same-chain lookahead preserves the previous and next scene pixels");
    check(f.handoffs[1]-f.handoffs[0]>=period,"same-chain lookahead retains strict physical cadence");
    std::printf("%s same-chain GPU lookahead with unreleased next target and exact FIFO pixels PASS\n",d12?"D3D12":"D3D11");
}
void changing_overlay_lookahead() {
    Fixture f(true);auto a=f.make_chain(),b=f.make_chain(),overlay=f.make_chain();
    f.write(overlay,20);f.write(a,40);f.begin_virtual();xr_ok(f.submit(a,1,overlay),"first changing-overlay frame");f.wait_entered();
    const auto previous=f.chains.at(overlay).released;
    std::promise<void> ready;auto seen=ready.get_future();
    f.prepared_callback=[&](std::uint64_t seq){if(seq==2)ready.set_value();};
    f.write(overlay,60);f.write(b,80);f.begin_virtual();xr_ok(f.submit(b,2,overlay),"next changing-overlay frame");
    check(seen.wait_for(3s)==std::future_status::ready,"changing shared overlay must not prevent next scene and overlay GPU preparation");
    auto& real=f.chains.at(overlay);
    check(real.owned && real.waited && real.released==previous,"new overlay stays waited/unreleased while previous frame captures old overlay");
    check(f.real_acquires==4 && f.chains.size()==3,"changing-overlay lookahead reuses existing real chains only");
    f.unblock();f.wait_count(2);xr_ok(f.transport->drain(),"changing-overlay lookahead drain");
    check(f.pixels==std::vector<unsigned>({40,80}),"changing shared overlay preserves both scene images");
    check(f.overlay_pixels==std::vector<unsigned>({20,60}),"native End captures previous overlay then next overlay, never the future released image");
    check(f.chains.at(overlay).released!=previous && !f.chains.at(overlay).owned,"new overlay is released only for its own FIFO frame");
    std::puts("Changing shared overlay preserves next-scene GPU lookahead without early release PASS");
}
void stop_prepared_target() {
    Fixture f(true);auto chain=f.make_chain();
    f.write(chain,40);f.begin_virtual();xr_ok(f.submit(chain,1),"stop target first input");f.wait_entered();
    std::promise<void> ready;auto seen=ready.get_future();
    f.prepared_callback=[&](std::uint64_t seq){if(seq==2)ready.set_value();};
    f.write(chain,80);f.begin_virtual();xr_ok(f.submit(chain,2),"stop target next input");
    check(seen.wait_for(3s)==std::future_status::ready,"stop test owns a GPU-complete unreleased target");
    auto stopped=std::async(std::launch::async,[&]{f.transport->stop();});
    const auto limit=std::chrono::steady_clock::now()+3s;
    for(;;) {XrFrameState prediction{XR_TYPE_FRAME_STATE};
        if(f.transport->predict_frame(&prediction)==XR_ERROR_SESSION_NOT_RUNNING)break;
        check(std::chrono::steady_clock::now()<limit,"stop must mark the endpoint stopped before waiting for native End");std::this_thread::yield();}
    f.unblock();check(stopped.wait_for(3s)==std::future_status::ready,"stop drains an unreleased prepared image");stopped.get();
    check(f.real_ends==1 && !f.chains.at(chain).owned,"stop releases canceled prepared target without presenting it");
    f.prepared_callback={};xr_ok(f.transport->start(),"restart after pending target cleanup");
    f.begin_virtual();xr_ok(f.submit(chain,3),"restart retained private input");f.wait_count(2);xr_ok(f.transport->drain(),"restart target drain");
    check(f.pixels==std::vector<unsigned>({40,80}),"restart copies retained private source after canceled real target cleanup");
    std::puts("Stop releases an unpresented waited target and preserves restart ownership PASS");
}
void reused_real_index(bool cancel) {
    Fixture f(true);f.reuse_current_real_image=true;auto chain=f.make_chain();
    f.write(chain,40);f.begin_virtual();xr_ok(f.submit(chain,1),"reused-index first input");f.wait_entered();
    std::promise<void> acquired;auto seen=acquired.get_future();
    f.image_wait_callback=[&](XrSwapchain h,unsigned){if(h==chain && f.real_acquires==2)acquired.set_value();};
    f.write(chain,80);f.begin_virtual();xr_ok(f.submit(chain,2),"reused-index next input");
    check(seen.wait_for(3s)==std::future_status::ready,"runtime returns the still-current physical index for the next target");
    {std::scoped_lock lock(f.gpu);check(f.read_pixel(f.chains.at(chain))==40,"next copy must not overwrite an older retained generation sharing the same real index");}
    if(cancel) {
        auto stopped=std::async(std::launch::async,[&]{f.transport->stop();});
        const auto limit=std::chrono::steady_clock::now()+3s;
        for(;;){XrFrameState prediction{XR_TYPE_FRAME_STATE};if(f.transport->predict_frame(&prediction)==XR_ERROR_SESSION_NOT_RUNNING)break;
            check(std::chrono::steady_clock::now()<limit,"stop wakes real-index lease wait");std::this_thread::yield();}
        f.unblock();check(stopped.wait_for(3s)==std::future_status::ready,"stop drains a real-index reuse wait");stopped.get();
        check(f.pixels==std::vector<unsigned>({40}) && !f.chains.at(chain).owned,"canceling an aliased target preserves prior pixels and releases acquired ownership");
    } else {
        f.unblock();f.wait_count(2);xr_ok(f.transport->drain(),"reused-index drain");
        check(f.pixels==std::vector<unsigned>({40,80}),"runtime index reuse waits only for the old generation then preserves both FIFO images");
    }
    std::printf("Reused physical image index protects retained pixels%s PASS\n",cancel?" and stops cleanly":"");
}
void static_image_repeat() {
    Fixture f(true);f.unblock();auto chain=f.make_chain(true);f.write(chain,70);
    for(unsigned n=1;n<=4;++n){f.begin_virtual();xr_ok(f.submit(chain,float(n)),"repeat immutable static source");f.wait_count(n);xr_ok(f.transport->drain(),"static repeat drain");}
    check(f.real_acquires==1,"static repeated image reuses the sole runtime acquisition after users reach zero");
    unsigned index{};check(f.transport->acquire_image(chain,nullptr,&index)==XR_ERROR_CALL_ORDER_INVALID,"private static image cannot be acquired again after release");
    f.transport->stop();xr_ok(f.transport->start(),"static retained chain restart");
    f.begin_virtual();xr_ok(f.submit(chain,5),"repeat static source after session restart");f.wait_count(5);xr_ok(f.transport->drain(),"static restart drain");
    check(f.real_acquires==1 && f.pixels==std::vector<unsigned>(5,70),"static generation survives session restart without a second physical acquire/release");
    std::puts("Static image repeats retain one physical acquisition across drained frames and restart PASS");
}
void stop_first_static_target() {
    Fixture f(true);f.unblock();auto chain=f.make_chain(true);f.write(chain,70);
    std::promise<void> entered,proceed;auto seen=entered.get_future();auto gate=proceed.get_future();
    f.image_wait_callback=[&](XrSwapchain h,unsigned){if(h==chain){entered.set_value();gate.wait();}};
    f.begin_virtual();xr_ok(f.submit(chain,1),"first static target before cancellation");
    check(seen.wait_for(3s)==std::future_status::ready,"static first target is acquired/waited before GPUcopy");
    auto stopped=std::async(std::launch::async,[&]{f.transport->stop();});
    const auto limit=std::chrono::steady_clock::now()+3s;
    for(;;){XrFrameState prediction{XR_TYPE_FRAME_STATE};if(f.transport->predict_frame(&prediction)==XR_ERROR_SESSION_NOT_RUNNING)break;
        check(std::chrono::steady_clock::now()<limit,"stop marks static target cancellation before native Wait returns");std::this_thread::yield();}
    proceed.set_value();check(stopped.wait_for(3s)==std::future_status::ready,"stop finishes the first static GPUcopy and releases its one acquired target");stopped.get();
    check(f.real_acquires==1 && !f.chains.at(chain).owned && f.real_ends==0,"canceled static target is released once without presenting");
    f.image_wait_callback={};xr_ok(f.transport->start(),"restart after canceled first static target");
    f.begin_virtual();xr_ok(f.submit(chain,2),"reuse completed static target after cancellation");f.wait_count(1);xr_ok(f.transport->drain(),"canceled static restart drain");
    check(f.real_acquires==1 && f.pixels==std::vector<unsigned>({70}),"restart presents the exact static source without forbidden reacquisition");
    std::puts("Stop after first static Wait finishes its safe GPUcopy and restarts with one acquisition PASS");
}
void overlapped_native_wait(bool cancel) {
    std::promise<void> entered,release;auto seen=entered.get_future();auto gate=release.get_future();
    Fixture f(true,true,[&](unsigned n){if(n==2)return 14'000;if(n==3){entered.set_value();gate.wait();}return 0;});
    auto chain=f.make_chain();f.write(chain,70);
    for(unsigned n=0;n<2;++n){f.begin_virtual();xr_ok(f.submit(chain,float(n)),"overlapped native Wait input");}
    check(seen.wait_for(3s)==std::future_status::ready,"next native Wait must start before the current End completes");
    f.wait_entered();f.unblock();f.wait_count(1);
    check(f.wait_thread && f.wait_thread!=f.delivery_thread,"native Wait must run independently of Begin/End delivery");
    check(f.pixels==std::vector<unsigned>({70}),"current frame must deliver while the next native Wait is still blocked");
    if(cancel) {
        auto stopped=std::async(std::launch::async,[&]{f.transport->stop();});
        check(stopped.wait_for(30ms)==std::future_status::timeout,"stop cannot abandon an in-flight native Wait");
        release.set_value();check(stopped.wait_for(3s)==std::future_status::ready,"stop must join and balance overlapped Wait");stopped.get();
        check(!f.cycle_waited && !f.cycle_begun && f.real_ends==1,"canceled lookahead is closed once without a phantom content frame");
        xr_ok(f.transport->start(),"restart after overlapped native Wait stop");f.begin_virtual();xr_ok(f.submit(chain,3),"restart input after joined Wait");f.wait_count(2);xr_ok(f.transport->drain(),"overlapped restart drain");
    } else {release.set_value();f.wait_count(2);xr_ok(f.transport->drain(),"overlapped Wait drain");}
    check(f.pixels==std::vector<unsigned>({70,70}),"overlapped native Wait keeps exact FIFO images");
    for(unsigned n=1;n<f.handoffs.size();++n)check(f.handoffs[n]-f.handoffs[n-1]>=period,"overlapped native Wait cannot shorten the physical interval");
    std::puts(cancel?"Overlapped native Wait stop/join/cleanup/restart PASS":"Blocked next native Wait does not block current delivery PASS");
}
void independent_startup_session_test(bool d12) {
    independent_fixture_mode=true;
    {
        Fixture f(d12);f.throttled=false;f.unblock();
        const auto quiet=[&] {
            std::this_thread::sleep_for(75ms);
            check(f.real_waits==0 && f.real_begins==0 && f.empty_ends==0 && f.real_ends==0,
                "Independent must not drive a temporary session before application frame demand");
        };
        quiet();
        auto stopped=std::async(std::launch::async,[&]{f.transport->stop();});
        check(stopped.wait_for(1s)==std::future_status::ready,"unused startup session stops without a native frame wait");stopped.get();
        check(!f.cycle_waited && !f.cycle_begun,"unused startup session has no native cycle to close");
        xr_ok(f.transport->start(),"restart unused startup session");quiet();
        // Invalid prediction requests must not activate the native frame loop.
        check(f.transport->predict_frame(nullptr)==XR_ERROR_VALIDATION_FAILURE,"invalid startup prediction refused");quiet();
        auto chain=f.make_chain();f.write(chain,70);
        f.begin_virtual();
        std::this_thread::sleep_for(75ms);
        check(f.real_waits==1 && f.real_begins==0 && f.empty_ends==0 && f.real_ends==0,
            "Independent must not spin native Begin/End before first application xrEndFrame");
        xr_ok(f.submit(chain,1),"first application frame activates Independent");
        f.wait_count(1);xr_ok(f.transport->drain(),"first application frame drains");
        check(!f.pixels.empty() && f.pixels.front()==70,"first requested frame keeps exact pixels");
        f.transport->stop();
        check(!f.cycle_waited && !f.cycle_begun,"active session still balances native cycles on stop");
    }
    // OpenComposite (e.g. Skyrim VR) waits/begins once on a throwaway startup
    // session without submitting xrEndFrame before xrDestroySession. Keep the
    // single seed Wait without spinning Begin/End cycles or sending a phantom
    // empty xrEndFrame on destroy.
    {
        Fixture f(d12);f.throttled=false;f.unblock();
        f.begin_virtual();
        std::this_thread::sleep_for(75ms);
        check(f.real_waits==1 && f.real_begins==0 && f.empty_ends==0 && f.real_ends==0,
            "throwaway startup session must stay quiet after seed Wait");
        f.transport->stop(true);
        check(f.real_waits==1 && f.real_begins==0 && f.empty_ends==0 && f.real_ends==0,
            "destroying a throwaway startup session without frames must not submit an empty xrEndFrame");
    }
    independent_fixture_mode=false;
    std::printf("INDEPENDENT_STARTUP d12=%d unused session quiet; stop/restart/first frame PASS\n",d12);
}
void independent_wait_overlap(bool d12,bool cancel) {
    independent_fixture_mode=true;
    std::promise<void> entered,release;auto seen=entered.get_future();auto gate=release.get_future();
    Fixture f(d12,true,[&](unsigned n){if(n==2){entered.set_value();gate.wait();}return 0;});
    f.throttled=false;
    auto chain=f.make_chain();f.write(chain,70);
    for(unsigned n=0;n<2;++n){f.begin_virtual();xr_ok(f.submit(chain,float(n)),"Independent serial Wait input");}
    f.wait_entered();
    // Phase 1 (U1): xrWaitFrame(N+1) must NOT overlap xrEndFrame(N).
    check(seen.wait_for(30ms)==std::future_status::timeout,"Independent next Wait must not start while current End is still held");
    f.unblock();f.wait_count(1);
    check(seen.wait_for(3s)==std::future_status::ready,"Independent next Wait starts serially after current End returns");
    check(f.wait_thread && f.wait_thread==f.delivery_thread,"Independent Wait must run on the exact same thread as Begin/End");
    check(f.overlapped_wait_count.load()==0,"Independent serial pacing must have zero overlapped Wait calls");
    check(f.discarded_clocks.load()==0,"Independent serial pacing must emit zero XR_FRAME_DISCARDED cycles");
    check(f.pixels==std::vector<unsigned>({70}),"first handoff completes cleanly before serial next Wait");
    if(cancel) {
        auto stopped=std::async(std::launch::async,[&]{f.transport->stop();});
        check(stopped.wait_for(30ms)==std::future_status::timeout,"Independent stop must join its in-flight serial Wait");
        release.set_value();check(stopped.wait_for(3s)==std::future_status::ready,"Independent stop joins and closes in-flight Wait");stopped.get();
        check(!f.cycle_waited && !f.cycle_begun && f.real_ends==1,"Independent cancellation balances the Wait cleanly without phantom content");
        xr_ok(f.transport->start(),"Independent restart after joined serial Wait");f.begin_virtual();xr_ok(f.submit(chain,3),"Independent restart content");
    } else release.set_value();
    f.wait_count(2);xr_ok(f.transport->drain(),"Independent serial Wait drain");
    check(f.pixels==std::vector<unsigned>({70,70}),"Independent serial Wait preserves exact FIFO images");
    if(!cancel)for(unsigned n=1;n<f.handoffs.size();++n)
        check(f.handoffs[n]-f.handoffs[n-1]>period/2,"Independent serial Wait cannot create same-slot bursts");
    f.transport->stop();check(!f.cycle_waited && !f.cycle_begun,"Independent stop leaves no native Wait/Begin open");
    independent_fixture_mode=false;
    std::printf("INDEPENDENT_NATIVE_WAIT d12=%d cancel=%d serial same-thread Wait after End; FIFO/join/restart PASS\n",d12,cancel);
}
void independent_wait_failure() {
    independent_fixture_mode=true;
    Fixture f(true);f.throttled=false;f.fail_wait_call=2;
    auto chain=f.make_chain();f.write(chain,70);
    for(unsigned n=0;n<2;++n){f.begin_virtual();xr_ok(f.submit(chain,float(n)),"Independent future Wait failure input");}
    f.wait_entered();f.unblock();f.wait_count(1);
    check(f.transport->drain()==XR_ERROR_RUNTIME_FAILURE,"Independent future Wait failure propagates after current handoff");
    f.transport->stop();check(f.pixels==std::vector<unsigned>({70}) && !f.cycle_waited && !f.cycle_begun,"Independent future Wait failure retains current pixels and closes ownership");
    independent_fixture_mode=false;std::puts("INDEPENDENT_NATIVE_WAIT future failure PASS");
}
void overlapped_wait_failure() {
    Fixture f(true,true,[](unsigned n){return n==2?14'000:0;});f.fail_wait_call=3;
    auto chain=f.make_chain();f.write(chain,70);
    for(unsigned n=0;n<2;++n){f.begin_virtual();xr_ok(f.submit(chain,float(n)),"queued native failure input");}
    f.wait_entered();f.unblock();f.wait_count(1);
    check(f.transport->drain()==XR_ERROR_RUNTIME_FAILURE,"future native Wait error must propagate after the current handoff");
    check(f.pixels==std::vector<unsigned>({70}),"future Wait failure cannot erase the current valid content frame");
    f.transport->stop();check(!f.cycle_waited && !f.cycle_begun,"failed lookahead leaves no native frame open");
    std::puts("Future native Wait failure preserves current delivery and propagates PASS");
}
void physical_clock_pipeline(bool d12) {
    Fixture f(d12,true,{},true);f.unblock();f.throttled=false;
    auto chain=f.make_chain();std::vector<unsigned> expected;
    f.preparation_callback=[&](std::uint64_t seq){if(seq%5==0)std::this_thread::sleep_for(5ms);};
    for(unsigned n=0;n<24;++n){const auto color=40+n*3;f.write(chain,color);expected.push_back(color);f.begin_virtual();xr_ok(f.submit(chain,float(n)),"physical-clock irregular input");if(n%7==0)std::this_thread::sleep_for(9ms);}
    f.wait_count(24);xr_ok(f.transport->drain(),"physical-clock drain");
    check(f.pixels==expected,"physical clock retained every exact FIFO image");
    std::uint64_t previous{};
    std::int64_t largest{};
    for(auto at:f.handoffs){const auto elapsed=at-f.physical_origin+1'000'000;const auto slot=static_cast<std::uint64_t>(elapsed/period);const auto phase=elapsed%period;
        if(phase>=300'000)std::fprintf(stderr,"physical phase%lldns at slot%llu\n",static_cast<long long>(phase),slot);
        check(phase<300'000 && slot>previous,"handoff must stay on absolute headset slots after late preparation");previous=slot;largest=std::max(largest,phase);}
    for(unsigned n=1;n<f.handoffs.size();++n)check(f.handoffs[n]-f.handoffs[n-1]>=period-100'000,"physical-clock correction cannot burst outputs");
    std::printf("%s absolute physical slots,24exact FIFO pixels, late-preparation phase recovery, largest%.3fms PASS\n",d12?"D3D12":"D3D11",largest/1e6);
}
void native_end_advance(bool d12) {
    Fixture f(d12,true,{},true);f.unblock();f.throttled=false;f.simulated_submit_ns=350'000;
    auto chain=f.make_chain();std::vector<unsigned> expected;
    for(unsigned n=0;n<12;++n){const auto color=60+n;f.write(chain,color);expected.push_back(color);f.begin_virtual();xr_ok(f.submit(chain,float(n)),"early native End input");}
    f.wait_count(12);xr_ok(f.transport->drain(),"early native End drain");
    check(f.pixels==expected && f.submit_receipts.size()==12,"early native End retains every copied source and actual runtime receipt");
    for(unsigned n=0;n<f.handoffs.size();++n) {
        const auto shifted=f.handoffs[n]-f.physical_origin+1'000'000;
        check(shifted%period<300'000,"actual native End entry must occur 1ms before headset vsync, not just earlier Wait/Begin");
        const auto physical_edge=f.physical_origin+(shifted/period)*period;
        check(f.submit_receipts[n]<=physical_edge-300'000,"native submission work must finish with real compositor headroom");
        if(n)check(f.handoffs[n]-f.handoffs[n-1]>=period-100'000,"advanced End cannot catch up with a shortened interval");
    }
    std::printf("%s actual native End1ms early,350us native submit work before vsync, exact FIFO pixels and physical cadence PASS\n",d12?"D3D12":"D3D11");
}
void late_physical_clock() {
    Fixture f(true,true,{},true);f.physical_clock_enabled=false;f.unblock();f.throttled=false;
    auto chain=f.make_chain();f.write(chain,70);
    for(unsigned n=0;n<3;++n){f.begin_virtual();xr_ok(f.submit(chain,float(n)),"unavailable physical clock input");f.wait_count(n+1);xr_ok(f.transport->drain(),"unavailable clock drain");}
    f.physical_clock_enabled=true;
    for(unsigned n=3;n<9;++n){f.begin_virtual();xr_ok(f.submit(chain,float(n)),"late physical clock input");}
    f.wait_count(9);xr_ok(f.transport->drain(),"late physical clock drain");
    check(f.pixels==std::vector<unsigned>(9,70),"late physical-clock activation must preserve every queued image");
    for(unsigned n=3;n<f.handoffs.size();++n){check((f.handoffs[n]-f.physical_origin+1'000'000)%period<300'000,"late physical clock must anchor to display phase");check(f.handoffs[n]-f.handoffs[n-1]>=period-100'000,"first anchored slot cannot burst after fallback");}
    std::puts("Late physical-clock availability transitions from fallback without a burst or lost image PASS");
}
void stale_native_clock(bool d12,bool directed=true,bool clean=false) {
    Fixture f(d12,true,{},true);f.unblock();f.throttled=false;
    if(!directed)xr_ok(f.transport->set_director_enabled(false),"Framework expired-cycle test");
    f.transport->set_clean_bypass(clean);
    check(f.transport->clean_bypass_enabled()==clean,"clean bypass policy applied");
    auto chain=f.make_chain();std::vector<unsigned> expected;
    for(unsigned n=0;n<6;++n) {
        if(n==2 || n==4) {
            // A sparse producer resumes after the next native clock would
            // have elapsed. SteamVR can still return the previous target+P.
            std::this_thread::sleep_for(65ms);f.stale_next_clock=true;
        }
        const auto color=60+n*7;f.write(chain,color);expected.push_back(color);
        f.begin_virtual();xr_ok(f.submit(chain,float(n)),"sparse input with stale native prediction");
        f.wait_count(n+1);
    }
    xr_ok(f.transport->drain(),"renewed native clocks drain");f.transport->stop();
    check(f.discarded_clocks>=2,"native cycle validity remains mandatory even in clean all-off bypass");
    check(f.pixels==expected && f.real_ends==6,"renewing native clocks cannot drop, repeat or invent a content frame");
    check(!f.cycle_waited && !f.cycle_begun,"renewed cycles remain balanced on stop");
    check(f.real_begins==f.real_ends+f.empty_ends+f.discarded_clocks,"every native Begin is ended or explicitly discarded");
    check(f.wait_thread!=f.delivery_thread,"cycle renewal preserves the independent Wait worker");
    std::puts(d12?"D12 stale native clock renewal retains all six exact FIFO images PASS":"D11 stale native clock renewal retains all six exact FIFO images PASS");
}
void held_aer_virtual_cycles(bool d12) {
    Fixture f(d12,true,{},true);f.unblock();f.throttled=false;
    auto chain=f.make_chain();f.write(chain,80);f.begin_virtual();
    xr_ok(f.submit(chain,1),"initial coherent AER content");f.wait_count(1);
    for(unsigned poll=0;poll<12;++poll) {
        f.begin_virtual();
        f.transport->pair_next_end_with_previous();f.transport->set_next_end_content_time(1);
        xr_ok(f.transport->discard_virtual_frame(),"held poll closes only virtual Begin");
        check(f.transport->discard_virtual_frame()==XR_ERROR_CALL_ORDER_INVALID,"held poll cannot close Begin twice");
    }
    check(f.real_ends==1,"held AER polls must not accept raw or duplicated native content");
    f.write(chain,120);f.begin_virtual();xr_ok(f.submit(chain,2),"fresh source follows held polls");f.wait_count(2);
    xr_ok(f.transport->drain(),"held poll drain");f.transport->stop();
    check(f.pixels==std::vector<unsigned>({80,120}),"fresh coherent images retain exact FIFO order across held polls");
    check(!f.cycle_waited && !f.cycle_begun,"held polls preserve native call ownership");
}
void clean_bypass_admission(bool d12,bool reenable=false,bool virtual_prediction=false) {
    Fixture f(d12,true,{},true);f.throttled=false;
    auto chain=f.make_chain();f.transport->set_clean_bypass(true);
    f.write(chain,91);f.begin_virtual();xr_ok(f.submit(chain,1),"clean first input");f.wait_entered();
    auto next=std::async(std::launch::async,[&]{XrFrameState prediction{XR_TYPE_FRAME_STATE};
        if(virtual_prediction) {
            auto admitted=f.transport->wait_for_clean_admission();
            return XR_FAILED(admitted)?admitted:f.transport->predict_frame(&prediction);
        }
        return f.transport->wait_frame(nullptr,&prediction);});
    const bool blocked=next.wait_for(40ms)==std::future_status::timeout;
    bool resumed=true;
    if(reenable) {
        f.transport->set_clean_bypass(false);
        resumed=next.wait_for(1s)==std::future_status::ready;
    }
    f.unblock();check(next.wait_for(2s)==std::future_status::ready,"native delivery releases next clean Wait");
    check(resumed,"live reenable wakes clean admission before the held native End returns");
    xr_ok(next.get(),"clean Wait after previous native output");
    if(virtual_prediction) {
        check(f.transport->begin_frame(nullptr)==XR_ERROR_CALL_ORDER_INVALID,"admission-only prediction manufactured a native Wait ticket");
        XrFrameState clock{XR_TYPE_FRAME_STATE};xr_ok(f.transport->wait_frame(nullptr,&clock),"presenter retains actual Wait ownership");
    }
    xr_ok(f.transport->begin_frame(nullptr),"clean second Begin");f.write(chain,92);
    xr_ok(f.submit(chain,2),"clean second input");f.wait_count(2);
    xr_ok(f.transport->drain(),"clean admission drain");f.transport->stop();
    check(blocked,"all-off backpressure belongs before next game render, not a full End FIFO");
    check(f.pixels==std::vector<unsigned>({91,92}),"clean admission keeps exact FIFO images");
    check(!f.cycle_waited && !f.cycle_begun,"clean admission balances native cycles");
}
void clean_bypass_roundtrip(bool d12) {
    Fixture f(d12,true,{},true);f.unblock();f.throttled=false;
    auto chain=f.make_chain();std::vector<unsigned> expected;
    for(unsigned n=0;n<9;++n) {
        if(n==0 || n==6) {
            f.transport->set_clean_bypass(true);
        }
        if(n==3)f.transport->set_clean_bypass(false);
        if(n%3==1) {std::this_thread::sleep_for(65ms);f.stale_next_clock=true;}
        if(n<3 || n>=6) {
            // Simulate timing hints left by an earlier generation transaction.
            f.transport->pair_next_end_with_previous();
            f.transport->set_next_end_content_time(1);
        }
        f.write(chain,80+n);expected.push_back(80+n);
        f.begin_virtual();xr_ok(f.submit(chain,float(n)),"clean/active/clean FIFO submission");
        f.wait_count(n+1);
        check(f.transport->clean_bypass_enabled()==(n<3 || n>=6),"live clean bypass follows all-off phases");
    }
    xr_ok(f.transport->drain(),"live clean bypass roundtrip drain");f.transport->stop();
    check(f.pixels==expected && f.real_ends==9,"Off/On/Off retains each exact source image once");
    check(f.real_begins==f.real_ends+f.empty_ends+f.discarded_clocks,"live clean bypass retains native call ownership");
}
// pattern 0: two stalled renewals in a row stop renewal. 1: a current renewal
// between stalls resets the count. 2: stalls more than 2s apart do not latch.
void stalled_native_renewal(bool d12,bool directed,int pattern) {
    Fixture f(d12,true,{},true);f.unblock();f.throttled=false;f.allow_expired_end=true;
    if(!directed)xr_ok(f.transport->set_director_enabled(false),"Framework stalled-renewal test");
    // At each gap the first Wait returns an expired cycle. stalled: its
    // renewals block 60ms (> 4 refreshes) and stay expired. renewals: the
    // native Begins discarded for that packet, -1 = at least one.
    struct Gap{unsigned frame;bool stalled;int renewals;std::chrono::milliseconds pause;};
    std::vector<Gap> gaps;
    if(pattern==0)gaps={{2,true,1,65ms},{4,true,1,65ms},{6,false,0,65ms},{8,false,0,65ms}};
    else if(pattern==1)gaps={{2,true,1,65ms},{4,false,-1,65ms},{6,true,1,65ms},{8,true,1,65ms},{10,false,0,65ms}};
    else gaps={{2,true,1,65ms},{4,true,1,2100ms},{6,true,1,65ms},{8,false,0,65ms}};
    // This fixture's D11 Director slots also renew current cycles between the
    // gaps (stage 23), which resets the count by design; D12 Director covers
    // the latch on the same consumer loop.
    const bool latch_checked=d12 || !directed;
    auto chain=f.make_chain();std::vector<unsigned> expected;unsigned stalls{};
    for(unsigned n=0;n<gaps.back().frame+2;++n) {
        const Gap* gap{};
        for(const auto& g:gaps)if(g.frame==n)gap=&g;
        if(gap) {
            std::this_thread::sleep_for(gap->pause);f.stale_next_clock=true;
            if(gap->stalled){f.stall_us=60'000;f.stall_from=f.real_waits+2;f.stall_count=20;++stalls;}
        }
        const auto discarded=f.discarded_clocks.load();
        const auto color=40+n*9;f.write(chain,color);expected.push_back(color);
        f.begin_virtual();xr_ok(f.submit(chain,float(n)),"input before a stalling native renewal");
        f.wait_count(n+1);f.stall_count=0;
        if(gap) {
            const auto renewed=f.discarded_clocks-discarded;
            if(gap->renewals<0)check(renewed>=1,"an expired cycle renews while the runtime renews current cycles");
            else if(gap->renewals)check(renewed==1,"a stalled renewal is not repeated for the same packet");
            else if(latch_checked)check(renewed==0,"after two stalled renewals in a row this transport no longer renews");
        }
    }
    xr_ok(f.transport->drain(),"stalled renewal drain");f.transport->stop();
    check(f.stalled_waits==stalls,"each stalled gap costs exactly one stalled Wait");
    check(f.stalled_traces==stalls,"each stalled renewal is traced once");
    check(f.pixels==expected && f.real_ends==expected.size(),"stalled renewals cannot drop, repeat or invent a content frame");
    check(!f.cycle_waited && !f.cycle_begun,"stalled renewals remain balanced on stop");
    check(f.real_begins==f.real_ends+f.empty_ends+f.discarded_clocks,"every native Begin is ended or explicitly discarded");
    static constexpr const char* names[]{"two in a row latch","a current renewal resets","2s apart do not latch"};
    std::printf("%s %s stalled native renewal: %s%s PASS\n",d12?"D12":"D11",directed?"Director":"Framework",names[pattern],latch_checked?"":" (latch not asserted)");
}
// Reproduce fast Wait followed by a Begin that consumes the prediction horizon.
// The failure injection bounds the old-code reproduction without hanging ctest.
void begin_delayed_renewal(bool d12,bool directed,bool short_expired) {
    Fixture f(d12,true,{},true);f.unblock();f.throttled=false;f.allow_expired_end=true;
    if(!directed)xr_ok(f.transport->set_director_enabled(false),"Framework delayed Begin");
    if(short_expired)f.prediction_horizon_ns=-period;
    else f.begin_callback=[](unsigned){std::this_thread::sleep_for(60ms);};
    f.fail_wait_call=40;
    auto chain=f.make_chain();std::vector<unsigned> expected;
    for(unsigned n=0;n<2;++n) {
        f.write(chain,51+n*31);expected.push_back(51+n*31);f.begin_virtual();
        xr_ok(f.submit(chain,float(n)),"source with expired-after-Begin prediction");
        f.wait_count(n+1);xr_ok(f.transport->drain(),"bounded delayed-Begin drain");
    }
    f.transport->stop();
    check(f.pixels==expected && f.real_ends==2,"renewal escape retains both exact GPU images once");
    check(f.positions==std::vector<float>({0,1}),"renewal escape retains source poses in FIFO order");
    check(f.discarded_clocks>0 && f.discarded_clocks<=16,"at most eight replacement Begins per packet");
    check(!f.cycle_waited && !f.cycle_begun,"renewal escape balances native ownership");
    check(f.real_begins==f.real_ends+f.empty_ends+f.discarded_clocks,"native Begins ended or explicitly discarded");
    std::printf("%s %s %s renewal escape PASS\n",d12?"D12":"D11",directed?"Director":"Framework",short_expired?"fast expired":"delayed Begin");
}
void native_renewal_failure() {
    Fixture f(true,true,{},true);f.unblock();f.throttled=false;
    auto chain=f.make_chain();f.write(chain,70);f.begin_virtual();xr_ok(f.submit(chain,1),"before native renewal failure");
    f.wait_count(1);xr_ok(f.transport->drain(),"first native renewal input drained");
    std::this_thread::sleep_for(65ms);f.stale_next_clock=true;f.fail_wait_call=f.real_waits+2;
    f.write(chain,90);f.begin_virtual();xr_ok(f.submit(chain,2),"input whose native renewal fails");
    check(f.transport->drain()==XR_ERROR_RUNTIME_FAILURE,"renewal Wait failure must reach the producer");
    f.transport->stop();
    check(f.pixels==std::vector<unsigned>({70}),"failed clock renewal cannot deliver the stale second frame or erase the prior frame");
    check(!f.cycle_waited && !f.cycle_begun,"failed renewal closes its previous begun native cycle");
    std::puts("Native clock renewal failure propagates and balances its prior Begin PASS");
}
void nonrenderable_native_clock() {
    Fixture f(true,true,{},true);f.unblock();f.throttled=false;
    auto chain=f.make_chain();f.write(chain,70);f.begin_virtual();xr_ok(f.submit(chain,1),"before nonrenderable native clock");
    f.wait_count(1);xr_ok(f.transport->drain(),"first visible input drained");
    std::this_thread::sleep_for(65ms);f.native_should_render=false;f.stale_next_clock=true;
    const auto discarded=f.discarded_clocks.load(),empty=f.empty_ends.load();
    f.write(chain,90);f.begin_virtual();xr_ok(f.submit(chain,2),"nonrenderable input with stale native clock");
    xr_ok(f.transport->drain(),"nonrenderable clock must close without a renewal spin");
    check(f.discarded_clocks==discarded && f.empty_ends==empty+1,"shouldRender false closes one empty native frame");
    f.native_should_render=true;f.write(chain,110);f.begin_virtual();xr_ok(f.submit(chain,3),"visible again after stale nonrenderable clock");
    f.wait_count(2);xr_ok(f.transport->drain(),"resumed visible native clock drains");f.transport->stop();
    check(f.pixels==std::vector<unsigned>({70,110}),"visibility recovery preserves subsequent content");
    std::puts("Nonrenderable expired cycle closes once and resumes visible delivery PASS");
}
void bounded_native_window(bool d12) {
    Fixture f(d12,true,{},true);f.unblock();f.throttled=false;
    auto chain=f.make_chain();std::vector<unsigned> expected;
    // This runtime returns now+P. A current prediction need only cover the
    // actual display edge, not another complete refresh after the handoff.
    for(unsigned n=0;n<6;++n){const auto color=50+n*9;f.write(chain,color);expected.push_back(color);f.begin_virtual();xr_ok(f.submit(chain,float(n)),"short-but-current native window input");}
    f.wait_count(6);xr_ok(f.transport->drain(),"bounded native-window drain");f.transport->stop();
    for(auto [seq,count]:f.window_renewals)check(count==1,"preventive renewal is bounded to one attempt for each source packet");
    check(std::any_of(f.native_windows.begin(),f.native_windows.end(),[](auto window){return window>0 && window<period;}),"a runtime unable to extend its future window must still make progress");
    check(f.pixels==expected && f.real_ends==6,"preventive renewal preserves all exact FIFO images without extra content Ends");
    check(f.real_begins==f.real_ends+f.empty_ends+f.discarded_clocks,"preventive Begin discards remain balanced on stop");
    std::puts(d12?"D12 short native-window renewal is bounded and retains exact content PASS":"D11 short native-window renewal is bounded and retains exact content PASS");
}
void quiet_native_clock(bool d12) {
    Fixture f(d12,true,{},true,false);f.unblock();f.throttled=false;
    auto chain=f.make_chain();std::vector<unsigned> expected;
    for(unsigned n=0;n<6;++n){
        if(n==2){f.wait_count(2);std::this_thread::sleep_for(65ms);f.stale_next_clock=true;}
        const auto color=60+n*7;f.write(chain,color);expected.push_back(color);f.begin_virtual();xr_ok(f.submit(chain,float(n)),"logging-off native input");}
    f.wait_count(6);xr_ok(f.transport->drain(),"logging-off native drain");f.transport->stop();
    check(f.discarded_clocks>0,"native clock renewal must remain active without diagnostic callbacks");
    check(f.window_renewals.empty(),"disabled diagnostic logging must not emit preventive-window traces");
    check(f.pixels==expected && f.real_ends==6,"logging-off delivery retains all exact FIFO images");
    check(f.real_begins==f.real_ends+f.empty_ends+f.discarded_clocks,"logging-off native clocks balance on stop");
    std::puts(d12?"D12 native clock renewal and exact FIFO delivery with logging off PASS":"D11 native clock renewal and exact FIFO delivery with logging off PASS");
}
void native_margin_scope(bool d12) {
    {
        Fixture f(d12);f.unblock();f.throttled=false;
        auto chain=f.make_chain();f.write(chain,70);f.slow_image_wait_ms=8;
        // The native cycle is already ready before each deliberately late
        // image wait/copy. This must not create a new native margin afterward.
        f.preparation_callback=[&](std::uint64_t seq){
            const auto limit=std::chrono::steady_clock::now()+3s;
            // Renewals add native Begins without consuming another input.
            // Match this packet's input ordinal, not the total Begin count.
            while(f.begun_input_ordinal<seq){check(std::chrono::steady_clock::now()<limit,"this input's native Begin overlaps late preparation");std::this_thread::yield();}
        };
        for(unsigned n=0;n<4;++n){f.begin_virtual();xr_ok(f.submit(chain,float(n)),"late preparation input");f.wait_count(n+1);xr_ok(f.transport->drain(),"late preparation drain");}
        check(f.native_margins.empty(),"late GPU preparation must not be charged another native1.1ms margin");
        check(f.pixels==std::vector<unsigned>(4,70),"late preparation retains all finite FIFO inputs");
        for(unsigned n=1;n<f.handoffs.size();++n)check(f.handoffs[n]-f.handoffs[n-1]>=period,"late preparation preserves physical minimum");
    }
    {
        Fixture f(d12,true,[](unsigned n){return n==2?8'000:0;});f.unblock();f.throttled=false;
        auto chain=f.make_chain();f.write(chain,80);
        f.begin_virtual();xr_ok(f.submit(chain,1),"late native input");f.wait_count(1);xr_ok(f.transport->drain(),"late native drain");
        check(!f.native_margins.empty(),"genuinely late native Begin still receives held presentation headroom");
        check(f.pixels==std::vector<unsigned>({80}),"native margin preserves the owned image");
    }
    std::printf("%s native headroom excludes late GPU preparation and retains late native margin PASS\n",d12?"D3D12":"D3D11");
}
void rising_native_wait() {
    Fixture f(true,true,[](unsigned n){return 200+std::min(n>8?n-8:0u,20u)*400;});f.unblock();f.throttled=false;
    // Reproduce the observed staircase: each call takes another0.4ms while
    // immutable pixels are already ready. The predictor must learn variation,
    // rather than missing every refresh by the same unreserved increment.
    auto chain=f.make_chain();f.write(chain,70);
    for(unsigned n=0;n<40;++n){f.begin_virtual();xr_ok(f.submit(chain,float(n)),"rising native Wait owned input");}
    f.wait_count(40);xr_ok(f.transport->drain(),"rising native Wait drain");
    unsigned late{};
    for(unsigned n=1;n<f.handoffs.size();++n){const auto delta=f.handoffs[n]-f.handoffs[n-1];check(delta>=period,"rising Wait retains strict physical minimum");if(n>=8 && n<=28 && delta>period+200'000)++late;}
    const auto average=(f.handoffs[28]-f.handoffs[8])/20;
    std::fprintf(stderr,"Rising native Wait: mean%.6fms, late%u/21\n",average/1e6,late);
    check(average<period+200'000 && late<=5,"rising runtime cost must not cause a persistent sub-refresh staircase with ready input");
    check(f.pixels==std::vector<unsigned>(40,70),"variable native entry retains every FIFO image");
    std::puts("Rising native Wait learns service-time variation without slowing production or shortening physical cadence PASS");
}
void fresh_runtime_window(bool d12,int wait_ms=0) {
    Fixture f(d12);f.throttled=false;auto chain=f.make_chain();f.write(chain,70);
    f.slow_frame_wait_ms=wait_ms;
    // Retaining a recent longer native Wait can leave some lead after a
    // shorter timer wake. V589 deliberately opens native entry another1ms
    // earlier, so allow exactly that increment in prediction age; the physical
    // minimum interval and all cadence/FIFO assertions remain unchanged.
    f.prediction_age_limit=wait_ms?4'000'000:2'000'000;
    for(unsigned n=0;n<12;++n) {
        f.begin_virtual();xr_ok(f.submit(chain,float(n)),"fresh-cycle immutable input");
        if(!n){f.wait_entered();f.unblock();}
    }
    f.wait_count(12);xr_ok(f.transport->drain(),"fresh runtime window drain");
    for(unsigned i=1;i<f.handoffs.size();++i){const auto delta=f.handoffs[i]-f.handoffs[i-1];if(delta<period)std::fprintf(stderr,"%s freshness interval%lldns required%lldns\n",d12?"D12":"D11",static_cast<long long>(delta),static_cast<long long>(period));check(delta>=period,"fresh runtime window preserves physical minimum");}
    check(f.pixels==std::vector<unsigned>(12,70),"fresh runtime window retains every accepted image");
    const auto oldest=*std::max_element(f.prediction_ages.begin(),f.prediction_ages.end());
    std::printf("%s fresh runtime prediction, native Wait%dms, oldest%.3fms under saturated ready FIFO PASS\n",d12?"D3D12":"D3D11",wait_ms,oldest/1e6);
}
void adaptive_source_refill(bool d12,std::size_t capacity=3) {
    Fixture f(d12,true,{},false,true,false,capacity);f.throttled=false;auto chain=f.make_chain();f.write(chain,40);
    f.begin_virtual();xr_ok(f.submit(chain,0),"adaptive first input");f.wait_entered();f.unblock();f.wait_count(1);
    std::this_thread::sleep_for(18ms); // deliberate gap, no throughput assertion
    for(unsigned n=1;n<5;++n){f.begin_virtual();xr_ok(f.submit(chain,float(n)),"adaptive irregular input");}
    f.wait_count(5);xr_ok(f.transport->drain(),"adaptive refill drain");
    check(!f.refill_margins.empty(),"late source must build automatic presentation margin");
    for(auto margin:f.refill_margins)check(margin>0 && margin<=period,"fallback refill must stay at one period regardless of two/three admission");
    check(f.pixels==std::vector<unsigned>(5,40),"irregular input must deliver all five accepted images without awaiting imaginary90fps");
    for(unsigned i=1;i<f.handoffs.size();++i)check(f.handoffs[i]-f.handoffs[i-1]>=period,"adaptive source refill must not catch up with a burst");
    std::printf("%s automatic source refill retains all finite irregular input, bounded3slots, strict cadence PASS\n",d12?"D3D12":"D3D11");
}
void native_delivery_receipts(bool d12) {
    Fixture f(d12);f.throttled=false;auto chain=f.make_chain();f.write(chain,88);
    const auto started=ns();auto cycle=std::make_shared<xrfg::InterfaceCycle>(started);
    auto generated=std::make_shared<xrfg::InterfaceDeliveryReceipt>(true);generated->synthetic_confirmed=true;
    auto real=std::make_shared<xrfg::InterfaceDeliveryReceipt>(false);
    cycle->synthetic_accepted(started,period);cycle->attach_native_delivery(generated);cycle->attach_native_delivery(real);
    f.begin_virtual();xr_ok(f.submit(chain,1,XR_NULL_HANDLE,generated),"observed synthetic accepted virtually");f.wait_entered();
    f.begin_virtual();xr_ok(f.submit(chain,2,XR_NULL_HANDLE,real),"observed real accepted while native End remains held");
    const auto producer_returned=ns();cycle->producer_returned(producer_returned);
    float cpu{},length{},estimated{};
    check(!cycle->read(producer_returned,cpu,length) && !cycle->read_minimum_cycle(producer_returned,estimated),"real GPU endpoint never publishes virtual success as native timing");
    std::this_thread::sleep_for(30ms); // deliberate native delay; not a throughput assertion
    f.unblock();f.wait_count(2);xr_ok(f.transport->drain(),"native observed drain");
    check(generated->outcome.load()==1 && real->outcome.load()==1,"both native outcomes published after success");
    check(real->entered_ns>producer_returned && real->returned_ns>=real->entered_ns,"real receipt includes downstream queue wait after producer return");
    check(cycle->read(producer_returned,cpu,length) && length>=30,"measured complete cycle contains deliberate native hold");
    check(cycle->read_minimum_cycle(producer_returned,estimated) && estimated<=length+.001F && estimated>=30,"actual native End completion drives runtime cycle");
    check(f.pixels==std::vector<unsigned>({88,88}) && f.chains.size()==1,"measurement leaves delivery pixels, count and resource ownership unchanged");
    xr_ok(f.transport->destroy_swapchain(chain),"observed chain cleanup");
    std::printf("%s native receipt: virtual return before physical delivery, held-End delay %.3fms, actual runtime completed cycle %.3fms PASS\n",d12?"D3D12":"D3D11",length,estimated);
}
void pooled_publication(bool reuse=false,bool d12=true) {
    Fixture f(d12);f.expected_views=2;f.native_chain_limit=2;f.throttled=false;f.reuse_current_real_image=reuse;
    std::array<std::array<XrSwapchain,4>,2> outputs{};
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    info.format=DXGI_FORMAT_R8G8B8A8_UNORM;info.width=info.height=info.arraySize=info.faceCount=info.mipCount=info.sampleCount=1;
    info.usageFlags=XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT|XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    for(unsigned eye=0;eye<2;++eye)for(auto& handle:outputs[eye])
        xr_ok(f.transport->create_swapchain(&info,&handle,D3D12_RESOURCE_STATE_RENDER_TARGET,1,reinterpret_cast<XrSwapchain>(eye+400)),"four independent private buffers fit one real sink per eye");
    check(f.chains.size()==2,"eight generated rings consume exactly two native handles");
    auto mappings=f.transport->native_swapchain_mapping();
    for(unsigned retry=0;!mappings && retry<1000;++retry){std::this_thread::yield();mappings=f.transport->native_swapchain_mapping();}
    check(mappings && mappings->size()==8,"inventory preserves all private buffer identities");
    std::vector<XrSwapchain> native;
    for(const auto& m:*mappings) {
        check(f.chains.contains(m.native),"inventory reports an actual downstream native handle");
        if(std::find(native.begin(),native.end(),m.native)==native.end())native.push_back(m.native);
    }
    check(native.size()==2,"eight logical outputs map to two native swapchains");
    XrSwapchain incompatible{};info.width=2;
    check(f.transport->create_swapchain(&info,&incompatible,D3D12_RESOURCE_STATE_RENDER_TARGET,1,reinterpret_cast<XrSwapchain>(400))==XR_ERROR_LIMIT_REACHED,"incompatible extent never aliases existing publication sink");
    info.width=1;check(f.chains.size()==2,"failed extra sink leaves working pools intact");
    auto submit=[&](unsigned slot,unsigned identity) {
        std::array<XrCompositionLayerProjectionView,2> views;
        for(unsigned eye=0;eye<2;++eye) {
            views[eye]={XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};views[eye].pose.orientation.w=1;
            views[eye].pose.position.x=float(identity);views[eye].subImage.swapchain=outputs[eye][slot];views[eye].subImage.imageRect.extent={1,1};
        }
        XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};projection.space=reinterpret_cast<XrSpace>(9);projection.viewCount=2;projection.views=views.data();
        auto* layer=reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);
        XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};end.displayTime=epoch+ns();end.environmentBlendMode=XR_ENVIRONMENT_BLEND_MODE_OPAQUE;end.layerCount=1;end.layers=&layer;
        f.begin_virtual();return f.transport->end_frame(&end);
    };
    for(unsigned slot=0;slot<4;++slot){f.write(outputs[0][slot],20+slot*30);f.write(outputs[1][slot],130+slot*30);}
    xr_ok(submit(0,1),"first pooled pair accepted");f.wait_entered();
    xr_ok(submit(1,2),"second pooled pair accepted despite held native End");
    xr_ok(submit(2,3),"third pooled pair accepted despite held native End");
    auto blocked=std::async(std::launch::async,[&]{return submit(3,4);});
    check(blocked.wait_for(40ms)==std::future_status::timeout,"pool retains original FIFO capacity/backpressure");
    f.unblock();check(blocked.wait_for(3s)==std::future_status::ready,"pooled FIFO retirement wakes producer");xr_ok(blocked.get(),"fourth pooled pair");
    f.wait_count(4);xr_ok(f.transport->drain(),"pooled first drain");
    // Same slot/generation numbers across virtual buffers must never reuse
    // another buffer's completed XR image; returning 0->1->0 tests that join.
    for(auto slot:{0U,1U,0U}){xr_ok(submit(slot,5+slot),"pooled return/repeat accepted");}
    f.wait_count(7);xr_ok(f.transport->drain(),"pooled return drain");
    check(f.pixels==std::vector<unsigned>({20,50,80,110,20,50,20}),"left native pixel sequence exact across private ring changes");
    check(f.right_pixels==std::vector<unsigned>({130,160,190,220,130,160,130}),"right eye never overwritten by left or following frame");
    for(auto& pair:f.stereo_handles)check(pair[0]!=pair[1] && pair==f.stereo_handles.front(),"one stable native sink per separate eye");
    for(unsigned i=1;i<f.handoffs.size();++i)check(f.handoffs[i]-f.handoffs[i-1]>=period,"pooled delivery preserves director cadence");
    auto& left=outputs[0];for(unsigned slot=0;slot<3;++slot)xr_ok(f.transport->destroy_swapchain(left[slot]),"destroy unused pooled ring");
    check(f.chains.size()==2,"shared publication survives other ring destruction");
    xr_ok(f.transport->destroy_swapchain(left[3]),"last left ring retires its native sink");check(f.chains.size()==1,"one eye publication released on final owner");
    for(auto handle:outputs[1])xr_ok(f.transport->destroy_swapchain(handle),"destroy right rings");check(f.chains.empty(),"all pooled native handles released");
    auto retired=f.transport->native_swapchain_mapping();
    for(unsigned retry=0;!retired && retry<1000;++retry){std::this_thread::yield();retired=f.transport->native_swapchain_mapping();}
    check(retired && retired->empty(),"retired publications leave no stale native inventory");
    // A fresh generation after a preset switch must not reuse a retired pool.
    XrSwapchain rebuilt{};xr_ok(f.transport->create_swapchain(&info,&rebuilt,D3D12_RESOURCE_STATE_RENDER_TARGET,1,reinterpret_cast<XrSwapchain>(400)),"rebuild retired pool");
    check(f.chains.size()==1,"preset rebuild creates one fresh sink");f.write(rebuilt,77);f.expected_views=1;
    f.begin_virtual();xr_ok(f.submit(rebuilt,9),"rebuilt pool delivery");f.wait_count(8);xr_ok(f.transport->drain(),"rebuilt pool drain");check(f.pixels.back()==77,"rebuilt source copied to new native sink");
    f.transport->stop();xr_ok(f.transport->start(),"pooled session restart");f.write(rebuilt,101);
    f.begin_virtual();xr_ok(f.submit(rebuilt,10),"retained pool after session restart");f.wait_count(9);xr_ok(f.transport->drain(),"restarted pool drain");check(f.pixels.back()==101,"restart retains correct publication ownership");
    xr_ok(f.transport->destroy_swapchain(rebuilt),"rebuilt pool cleanup");check(f.chains.empty(),"no native sink leak");
    std::puts("Pooled native publication: eight private rings/two real sinks, exact stereo FIFO pixels, backpressure, stable cadence, destruction and rebuild PASS");
}
void app_sink_pool_test(bool d12,bool independent,bool hold_until_end=true) {
    struct Scope {
        bool old_ind,old_share,old_hold;
        ~Scope(){independent_fixture_mode=old_ind;share_source_native_sink_fixture_mode=old_share;hold_shared_sink_until_end_fixture_mode=old_hold;}
    } scope{independent_fixture_mode,share_source_native_sink_fixture_mode,hold_shared_sink_until_end_fixture_mode};
    independent_fixture_mode=independent;share_source_native_sink_fixture_mode=true;hold_shared_sink_until_end_fixture_mode=hold_until_end;
    Fixture f(d12);f.expected_views=2;f.native_chain_limit=2;f.throttled=false;f.unblock();
    std::array<XrSwapchain,2> app{};
    XrSwapchainCreateInfo app_info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    app_info.format=DXGI_FORMAT_R8G8B8A8_UNORM;app_info.width=app_info.height=4;app_info.arraySize=app_info.faceCount=app_info.sampleCount=1;app_info.mipCount=3;
    app_info.usageFlags=XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT|XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    for(unsigned eye=0;eye<2;++eye)
        xr_ok(f.transport->create_swapchain(&app_info,&app[eye]),"create app stereo swapchain");
    check(f.chains.size()==2,"app stereo swapchains create two native sinks");
    XrSwapchainCreateInfo gen_info=app_info;
    gen_info.mipCount=1;
    gen_info.usageFlags|=XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT|XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    const auto gen_state=d12?D3D12_RESOURCE_STATE_COMMON:D3D12_RESOURCE_STATE_RENDER_TARGET;
    std::array<std::array<XrSwapchain,6>,2> outputs{};
    for(unsigned eye=0;eye<2;++eye)for(unsigned slot=0;slot<6;++slot)
        xr_ok(f.transport->create_swapchain(&gen_info,&outputs[eye][slot],gen_state,1,app[eye],nullptr,slot<2?0U:1U),
            "generated rings reuse app native sink across lanes, states and mipCount=1->3");
    check(f.chains.size()==2,"twelve generated rings add zero native swapchains");
    {
        unsigned count{};
        if(d12) {
            XrSwapchainImageD3D12KHR img{XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR};
            xr_ok(f.transport->enumerate_images(outputs[0][0],1,&count,reinterpret_cast<XrSwapchainImageBaseHeader*>(&img)),"enum private D12 mip");
            check(count==1 && img.texture->GetDesc().MipLevels==1,"private D12 ring keeps mipCount=1 even when sharing mipCount=3 app sink");
        } else {
            XrSwapchainImageD3D11KHR img{XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR};
            xr_ok(f.transport->enumerate_images(outputs[0][0],1,&count,reinterpret_cast<XrSwapchainImageBaseHeader*>(&img)),"enum private D11 mip");
            D3D11_TEXTURE2D_DESC d{};img.texture->GetDesc(&d);
            check(count==1 && d.MipLevels==1,"private D11 ring keeps mipCount=1 even when sharing mipCount=3 app sink");
        }
    }
    auto mappings=f.transport->native_swapchain_mapping();
    for(unsigned retry=0;!mappings && retry<1000;++retry){std::this_thread::yield();mappings=f.transport->native_swapchain_mapping();}
    check(mappings && mappings->size()==14,"inventory tracks 2 app + 12 generated chains");
    for(const auto& m:*mappings)check(m.native==app[0] || m.native==app[1],"every chain resolves to an app native sink");
    XrSwapchain incompatible{};gen_info.width=2;
    check(f.transport->create_swapchain(&gen_info,&incompatible,gen_state,1,app[0],nullptr,0)==XR_ERROR_LIMIT_REACHED,"incompatible extent never aliases app sink");
    gen_info.width=4;
    auto submit_pair=[&](XrSwapchain left,XrSwapchain right,unsigned id) {
        std::array<XrCompositionLayerProjectionView,2> views;
        std::array<XrSwapchain,2> handles{left,right};
        for(unsigned eye=0;eye<2;++eye) {
            views[eye]={XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};views[eye].pose.orientation.w=1;
            views[eye].pose.position.x=float(id);views[eye].subImage.swapchain=handles[eye];views[eye].subImage.imageRect.extent={1,1};
        }
        XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};projection.space=reinterpret_cast<XrSpace>(9);projection.viewCount=2;projection.views=views.data();
        auto* layer=reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);
        XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};end.displayTime=epoch+ns();end.environmentBlendMode=XR_ENVIRONMENT_BLEND_MODE_OPAQUE;end.layerCount=1;end.layers=&layer;
        f.begin_virtual();return f.transport->end_frame(&end);
    };
    f.write(app[0],15);f.write(app[1],115);
    xr_ok(submit_pair(app[0],app[1],1),"warmup app frame accepted");
    f.wait_count(1);xr_ok(f.transport->drain(),"warmup app drain");
    std::atomic_uint early_releases{},pre_end_acquires{},left_waits{},right_waits{};
    f.diagnostic_work=[&](int stage,std::uint64_t,std::int64_t){if(stage==73)++early_releases;};
    f.image_wait_callback=[&](XrSwapchain handle,unsigned) {
        if(handle!=app[0] && handle!=app[1])return;
        // After the warmup frame (real_ends==1), each burst frame k (1..4) may
        // acquire only after frame k-1's real.end() has returned (real_ends>=k).
        const auto n=(handle==app[0]?++left_waits:++right_waits);
        if(n>f.real_ends.load())++pre_end_acquires;
    };
    f.end_work_us=[](unsigned){return 2000u;};
    for(unsigned slot=0;slot<4;++slot){f.write(outputs[0][slot],35+slot*20);f.write(outputs[1][slot],135+slot*20);}
    for(unsigned slot=0;slot<4;++slot)
        xr_ok(submit_pair(outputs[0][slot],outputs[1][slot],2+slot),"burst generated frame on shared app sink");
    f.wait_count(5);xr_ok(f.transport->drain(),"burst generated drain");
    f.end_work_us={};f.image_wait_callback={};f.diagnostic_work={};
    if(hold_until_end) {
        check(early_releases==0,"shared app sink never early-releases before EndFrame when hold_shared_sink_until_end is set");
        check(pre_end_acquires==0,"shared app sink never acquires next frame before prior EndFrame completes when hold_shared_sink_until_end is set");
    }
    check(f.pixels==std::vector<unsigned>({15,35,55,75,95}),"left eye exact pixels across app and generated rings");
    check(f.right_pixels==std::vector<unsigned>({115,135,155,175,195}),"right eye exact pixels across app and generated rings");
    for(const auto& pair:f.stereo_handles)check(pair[0]==app[0] && pair[1]==app[1],"native delivery uses app handles only");
    for(unsigned eye=0;eye<2;++eye)for(auto handle:outputs[eye])xr_ok(f.transport->destroy_swapchain(handle),"destroy generated rings");
    check(f.chains.size()==2,"destroying all generated rings preserves app native sinks");
    std::array<XrSwapchain,2> rebuilt{};
    for(unsigned eye=0;eye<2;++eye)
        xr_ok(f.transport->create_swapchain(&gen_info,&rebuilt[eye],gen_state,1,app[eye],nullptr,1),"rebuild rings on preserved app sink");
    check(f.chains.size()==2,"rebuilt rings still add zero native swapchains");
    f.write(rebuilt[0],205);f.write(rebuilt[1],215);
    xr_ok(submit_pair(rebuilt[0],rebuilt[1],6),"rebuilt generated frame");
    f.wait_count(6);xr_ok(f.transport->drain(),"rebuilt drain");
    check(f.pixels.back()==205 && f.right_pixels.back()==215,"rebuilt pixels delivered through app sink");
    for(unsigned eye=0;eye<2;++eye)xr_ok(f.transport->destroy_swapchain(rebuilt[eye]),"destroy rebuilt rings");
    check(f.chains.size()==2,"app native sinks stay alive until app destroys them");
    for(unsigned eye=0;eye<2;++eye)xr_ok(f.transport->destroy_swapchain(app[eye]),"destroy app swapchains");
    check(f.chains.empty(),"app swapchain destruction releases native sinks cleanly");
    std::printf("%s %s shared app native sink: 0 extra sinks across 12 rings and rebuild PASS\n",d12?"D3D12":"D3D11",independent?"Independent":"Director");
}
void native_single_mip_passthrough_test(bool d12,bool share_sink) {
    struct Scope {
        bool old_ind,old_share;
        ~Scope(){independent_fixture_mode=old_ind;share_source_native_sink_fixture_mode=old_share;}
    } scope{independent_fixture_mode,share_source_native_sink_fixture_mode};
    independent_fixture_mode=true;share_source_native_sink_fixture_mode=share_sink;
    Fixture f(d12);f.native_force_single_mip=true;f.throttled=false;f.unblock();
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    info.format=DXGI_FORMAT_R8G8B8A8_UNORM;info.width=info.height=8;info.arraySize=info.faceCount=info.sampleCount=1;info.mipCount=4;
    info.usageFlags=XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT|XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    XrSwapchain app{};
    xr_ok(f.transport->create_swapchain(&info,&app),"create app mipCount=4 swapchain on 1-mip native runtime");
    unsigned count{};
    if(d12) {
        std::array<XrSwapchainImageD3D12KHR,3> imgs;for(auto& img:imgs)img={XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR};
        xr_ok(f.transport->enumerate_images(app,3,&count,reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data())),"enum private D12 on 1-mip native runtime");
        check(count>0 && imgs[0].texture->GetDesc().MipLevels==1,"private D12 image matches native 1-mip texture instead of inflating to info->mipCount=4");
    } else {
        std::array<XrSwapchainImageD3D11KHR,3> imgs;for(auto& img:imgs)img={XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR};
        xr_ok(f.transport->enumerate_images(app,3,&count,reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data())),"enum private D11 on 1-mip native runtime");
        D3D11_TEXTURE2D_DESC d{};imgs[0].texture->GetDesc(&d);
        check(count>0 && d.MipLevels==1,"private D11 image matches native 1-mip texture instead of inflating to info->mipCount=4");
    }
    f.write(app,173);f.begin_virtual();
    xr_ok(f.submit(app,1.0F),"submit mipCount=4 swapchain on 1-mip native runtime");
    f.wait_count(1);xr_ok(f.transport->drain(),"drain mipCount=4 swapchain");
    check(f.pixels.size()==1 && f.pixels[0]==173,"native 1-mip runtime receives exact pixels without CopyResource mip mismatch");
    xr_ok(f.transport->destroy_swapchain(app),"destroy app swapchain");
    std::printf("%s share_sink=%d 1-mip native runtime with mipCount=4 request: exact pixels PASS\n",d12?"D3D12":"D3D11",share_sink?1:0);
}
#include "private_vram_pool_tests.inc"
#include "owned_d11_output_tests.inc"
void adaptive_buffer_test(bool directed,bool d12) {
    Fixture f(d12,true,{},directed,true,false,3,true);f.throttled=false;f.unblock();
    // This case targets near-refresh service jitter, not expired/short native
    // cycles (covered independently). The fake Wait does not block on vsync.
    f.prediction_horizon_ns=period*4;
    xr_ok(f.transport->set_director_enabled(directed),"adaptive buffer pacing selection");
    f.end_work_us=[](unsigned n){return n%2?2000:0;};
    std::unordered_map<std::uint64_t,std::int64_t> native_targets,native_refills;
    std::int64_t refilled_total{};
    if(native_director_only_fixture_mode && directed)f.diagnostic_work=[&](int stage,std::uint64_t seq,std::int64_t at){
        if(stage==30){native_refills[seq]=at-refilled_total;refilled_total=at;}
        if(stage==39)native_targets[seq]=at;
    };
    const auto chain=f.make_chain();
    const unsigned count=224;
    for(unsigned n=1;n<=count;++n) {
        f.write(chain,(n%10+1)*17);f.begin_virtual();
        xr_ok(f.submit(chain,float(n)),"adaptive buffer owned input");
    }
    xr_ok(f.transport->drain(),"adaptive buffer drains exact native output");
    check(f.positions.size()==count && f.pixels.size()==count,"adaptive buffer lost or repeated a packet");
    for(unsigned n=1;n<=count;++n)
        check(f.positions[n-1]==float(n) && f.pixels[n-1]==(n%10+1)*17,"adaptive buffer changed source identity or GPU pixels");
    const auto elapsed=f.handoffs.back()-f.handoffs.front();
    const auto rate=double(count-1)*1e9/double(elapsed);
    std::fprintf(stderr,"BUFFER %s %s outputs=%u rate=%.3f learned=%zu refill=%zu\n",directed?"Director":"Framework",d12?"D12":"D11",count,rate,f.buffer_reserves.size(),f.buffer_refills.size());
    check(!f.buffer_reserves.empty() && !f.buffer_refills.empty(),"near-refresh jitter did not build actual timing reserve");
    std::int64_t filled{};for(auto v:f.buffer_refills){check(v>0 && v<=500'000,"unbounded refill step");filled+=v;}
    check(filled<=period*7/4,"adaptive buffer escaped the private fractional cap");
    for(const auto& [seq,increment]:native_refills) {
        check(seq>1 && seq<=count && increment>0,"native refill has an owned output and positive increment");
        check(native_targets.at(seq)>=f.handoffs[seq-2]+period+increment-100'000,
            "native refill did not add real time beyond the previous handoff plus one period");
        check(f.handoffs[seq-1]>=native_targets.at(seq)-100'000,
            "native handoff ignored the learned refill deadline");
    }
    check(rate>84 && rate<94,"buffer delay was charged repeatedly or output ran above refresh");
    const auto learned=f.buffer_reserves.size(),refills=f.buffer_refills.size();
    xr_ok(f.transport->set_buffer_capacity(3,false),"OFXR disabled clears timing even at unchanged capacity");
    xr_ok(f.transport->set_director_enabled(false),"disabled bypass");
    for(unsigned n=1;n<=12;++n){f.write(chain,99);f.begin_virtual();xr_ok(f.submit(chain,float(n+count)),"disabled reference");}
    xr_ok(f.transport->drain(),"disabled drain");
    check(f.buffer_reserves.size()==learned && f.buffer_refills.size()==refills,"disabled mode retained adaptive timing");
    auto shortest=period;
    for(unsigned n=count+1;n<f.handoffs.size();++n)shortest=std::min(shortest,f.handoffs[n]-f.handoffs[n-1]);
    check(shortest<period/2,"disabled mode retained the buffered Framework clock");
    xr_ok(f.transport->set_buffer_capacity(2,true),"buffer off drains and clears reserve");
    xr_ok(f.transport->set_buffer_capacity(3,true),"buffer re-enable");
    xr_ok(f.transport->destroy_swapchain(chain),"adaptive source cleanup");
    std::printf("%s %s adaptive buffer: %u exact outputs, %.2ffps, learned=%zu refill=%lldns, OFF reset PASS\n",d12?"D12":"D11",directed?"Director":"Framework",count,rate,learned,static_cast<long long>(filled));
}
void buffer_early_metadata(bool d12) {
    Fixture f(d12,true,{},false,true,false,3,true);f.throttled=false;f.unblock();f.prediction_horizon_ns=period*4;
    xr_ok(f.transport->set_director_enabled(false),"buffered Framework");
    std::unordered_map<std::uint64_t,std::int64_t> intended;
    f.diagnostic_work=[&](int stage,std::uint64_t seq,std::int64_t at){
        if(stage==31)intended[seq]=at;
        // Simulate variable optional bookkeeping. This used to execute AFTER
        // Framework's last sleep and appear directly as output jitter.
        if(stage==3 && seq%2){const auto until=ns()+800'000;while(ns()<until)YieldProcessor();}
    };
    const auto chain=f.make_chain();constexpr unsigned count=96;
    for(unsigned n=1;n<=count;++n){f.write(chain,77);f.begin_virtual();xr_ok(f.submit(chain,float(n)),"metadata buffer input");}
    xr_ok(f.transport->drain(),"metadata drain");check(f.positions.size()==count,"metadata lost output");
    std::vector<std::int64_t> lateness;
    for(unsigned n=8;n<count;++n)lateness.push_back(f.handoffs[n]-intended.at(n+1));
    std::sort(lateness.begin(),lateness.end());const auto p90=lateness[lateness.size()*9/10];
    std::printf("BUFFER early metadata %s p90 final entry lateness=%lldns\n",d12?"D12":"D11",static_cast<long long>(p90));
    check(p90<600'000,"optional metadata remains after the final buffered wait");
    check(d12?f.copy_clock_receipts==count:f.copy_clock_receipts==0,"GPU timing receipts present only on diagnostic D12 copies");
    xr_ok(f.transport->destroy_swapchain(chain),"metadata cleanup");
}
void buffer_release_before_begin(bool directed,bool enabled,bool alias) {
    Fixture f(true,true,{},true,true,false,3,enabled);
    f.unblock();f.throttled=false;f.prediction_horizon_ns=period*4;
    f.reuse_current_real_image=alias;
    xr_ok(f.transport->set_director_enabled(directed),"early-release Buffer policy");
    const auto chain=f.make_chain();
    std::promise<void> entered,unblock,prepared;
    auto native_enter=entered.get_future();auto release=unblock.get_future().share();
    auto second=prepared.get_future();
    f.begin_callback=[&](unsigned ordinal){if(ordinal==2){entered.set_value();release.wait();}};
    f.prepared_callback=[&](std::uint64_t seq){if(seq==2)prepared.set_value();};
    f.write(chain,77);f.begin_virtual();xr_ok(f.submit(chain,1),"first immutable buffered output");
    check(native_enter.wait_for(3s)==std::future_status::ready,"native Begin entered");
    f.write(chain,88);f.begin_virtual();xr_ok(f.submit(chain,2),"next output while native Begin blocks");
    const bool early=second.wait_for(150ms)==std::future_status::ready;
    unblock.set_value();f.wait_count(2);xr_ok(f.transport->drain(),"early-release drain");
    check(early==(enabled && !alias),alias?"reused physical image was overwritten before its End":
          enabled?"next copy remained gated by the prior native Begin":"unbuffered preparation order changed");
    check(f.pixels==std::vector<unsigned>({77,88}) && f.positions==std::vector<float>({1,2}),
          "early release preserves exact FIFO pixels and source poses");
    xr_ok(f.transport->destroy_swapchain(chain),"early-release cleanup");
    std::printf("D12 %s Buffer=%d alias=%d: preparation inside blocked Begin=%d, exact FIFO PASS\n",
                directed?"Director":"Framework",enabled,alias,early);
}
void buffer_early_release_cancel(bool directed,bool fail_begin) {
    Fixture f(true,true,{},true,true,false,3,true);
    f.unblock();f.throttled=false;f.prediction_horizon_ns=period*4;
    xr_ok(f.transport->set_director_enabled(directed),"early-release cancellation policy");
    const auto chain=f.make_chain();std::promise<void> entered,unblock;
    auto seen=entered.get_future();auto released=unblock.get_future().share();
    if(fail_begin)f.fail_begin_call=2;
    else f.begin_callback=[&](unsigned n){if(n==2){entered.set_value();released.wait();}};
    f.write(chain,77);f.begin_virtual();const auto accepted=f.submit(chain,1);
    check(XR_SUCCEEDED(accepted) || accepted==XR_ERROR_RUNTIME_FAILURE,"expected asynchronous Begin failure only");
    if(fail_begin) {
        check(XR_FAILED(f.transport->drain()),"native Begin failure must propagate after early release");
        f.transport->stop();
    } else {
        check(seen.wait_for(3s)==std::future_status::ready,"cancel fixture native Begin entered");
        auto stopped=std::async(std::launch::async,[&]{f.transport->stop();});
        const bool joined_early=stopped.wait_for(10ms)==std::future_status::ready;
        unblock.set_value();check(stopped.wait_for(3s)==std::future_status::ready,"early release stop joins native caller");stopped.get();
        check(!joined_early,"stop cannot retire an image while its native call is still active");
    }
    check(f.pixels.empty(),"failed/cancelled early-release frame cannot become a content End");
    f.begin_callback={};xr_ok(f.transport->start(),"early-release failure/cancel restart");
    f.write(chain,99);f.begin_virtual();xr_ok(f.submit(chain,9),"fresh output after early-release restart");
    f.wait_count(1);xr_ok(f.transport->drain(),"early-release restart drain");
    check(f.pixels==std::vector<unsigned>{99} && f.positions==std::vector<float>{9},
          "early-release restart must not revive the cancelled image/pose");
    xr_ok(f.transport->destroy_swapchain(chain),"early-release cancel cleanup");
    std::printf("D12 %s early release: %s, balanced restart and exact fresh pixels PASS\n",
                directed?"Director":"Framework",fail_begin?"Begin failure":"stop during Begin");
}
void buffer_cold_start_logging_off(bool directed) {
    Fixture f(true,true,{},true,false,false,3,true);
    f.unblock();f.throttled=false;f.prediction_horizon_ns=period*4;
    xr_ok(f.transport->set_director_enabled(directed),"cold-start Buffer policy");
    const auto chain=f.make_chain();
    for(unsigned n=1;n<=6;++n) {
        f.write(chain,n*20);f.begin_virtual();
        xr_ok(f.submit(chain,float(n)),"cold-start buffered image");
    }
    f.wait_count(6);xr_ok(f.transport->drain(),"cold-start buffered drain");
    check(f.pixels==std::vector<unsigned>({20,40,60,80,100,120}),
          "logging-off Buffer must deliver every exact image from the first frame");
    check(f.copy_clock_receipts==0 && f.source_ready_events==0,
          "cold-start progress cannot depend on diagnostic GPU queries or callbacks");
    f.transport->stop();xr_ok(f.transport->start(),"logging-off Buffer restart");
    f.write(chain,140);f.begin_virtual();xr_ok(f.submit(chain,7),"first image after restart");
    f.wait_count(7);xr_ok(f.transport->drain(),"logging-off restart drain");
    check(f.pixels.back()==140,"logging-off Buffer restart retains exact image");
    xr_ok(f.transport->destroy_swapchain(chain),"cold-start cleanup");
    std::printf("D12 %s Buffer ON before first frame, diagnostics OFF, restart PASS\n",
                directed?"Director":"Framework");
}
void native_contract_sparse_reference(bool d12) {
    Fixture f(d12,true,{},true);f.unblock();f.throttled=false;
    const auto caller=GetCurrentThreadId();const auto chain=f.make_chain();
    std::vector<unsigned> expected;
    const unsigned count=6;
    for(unsigned n=0;n<count;++n) {
        if(n==2 || n==4){std::this_thread::sleep_for(65ms);f.stale_next_clock=true;}
        const auto value=60+(n%20)*7;expected.push_back(value);f.write(chain,value);
        f.begin_virtual();xr_ok(f.submit(chain,float(n)),"native-contract sparse output");
        f.wait_count(n+1);
    }
    xr_ok(f.transport->drain(),"native-contract sparse drain");f.transport->stop();
    check(f.discarded_clocks>=2,"sparse reference must renew expired native cycles");
    check(f.pixels==expected && f.real_ends==count,"reference retains every exact FIFO image");
    check((f.wait_thread==f.delivery_thread) && f.delivery_thread!=caller,
          "configured Wait ownership and serialized frame consumer stay independent of production");
    check(!f.cycle_waited && !f.cycle_begun,"reference stop balances native cycles");
    check(f.real_begins==f.real_ends+f.empty_ends+f.discarded_clocks,
          "reference Begin has exactly one End or explicit discard");
    xr_ok(f.transport->destroy_swapchain(chain),"reference sparse cleanup");
    std::printf("Native-contract %s sparse exact pixels, cycle renewal and independent consumer PASS\n",d12?"D12":"D11");
}
void native_contract_reference_checks() {
    native_contract_fixture_mode=true;
    native_contract_sparse_reference(true);native_contract_sparse_reference(false);
    native_renewal_failure();nonrenderable_native_clock();
    copied_source_reuse(true);copied_source_reuse(false);
    buffer_early_release_cancel(true,false);buffer_early_release_cancel(true,true);
    buffer_cold_start_logging_off(true);
}
void native_refresh_policy_checks() {
    xrfg::PrivateRefreshWaitPolicy p;
    int64_t t=1'000'000'000;
    p.observe(t,period);
    for(int n=0;n<32;++n){t+=period*9/7;p.observe(t,period);check(!p.enabled(t),"70fps cannot arm90Hz lookahead");}
    const auto qualify=[&] {
        for(int n=0;n<16;++n){t+=period;p.observe(t,period);check(!p.enabled(t),"full median window alone cannot arm");}
        for(int n=0;n<90;++n){t+=period;p.observe(t,period);check(!p.enabled(t),"entry must wait at least one continuous second");}
        t+=period;p.observe(t,period);check(p.enabled(t),"one full second of qualified cadence arms lookahead");
    };
    qualify();
    for(int n=0;n<32;++n){t+=period+(n%2?500'000:-500'000);p.observe(t,period);check(p.enabled(t),"paired jitter retains active full-rate policy");}
    t+=period*9/7;p.observe(t,period);check(!p.enabled(t),"70fps disarms immediately, not after the entry second");
    qualify();
    t+=period*3;check(!p.enabled(t),"source pause disarms without another accepted image");
    for(int n=0;n<160;++n){t+=period*90/89;p.observe(t,period);check(!p.enabled(t),"89fps cannot sustain entry qualification");}
    t+=period;p.observe(t,0);check(!p.enabled(t),"unknown refresh cannot qualify");
    for(int n=0;n<160;++n){t+=period;p.observe(t,8'333'333);check(!p.enabled(t),"90fps cannot arm120Hz lookahead");}
    xrfg::PrivateRefreshWaitPolicy edge;
    const auto base=t+period*4,below=period*90/89;
    for(int n=0;n<240;++n){const auto at=base+n*below+(n%17==0?-500'000:0);edge.observe(at,period);check(!edge.enabled(at),"89fps plus observation jitter must not pulse early mode");}
    xrfg::PrivateRefreshWaitPolicy recovery;
    t+=period*1000;recovery.observe(t,period);
    for(int phase=0;phase<2;++phase){
        for(int n=0;n<80;++n){t+=period;recovery.observe(t,period);check(!recovery.enabled(t),"sub-second recovery cannot arm");}
        for(int n=0;n<16;++n){t+=period*9/7;recovery.observe(t,period);check(!recovery.enabled(t),"slow gap resets, short recoveries cannot accumulate");}
    }
    xrfg::PrivateRefreshWaitPolicy missed;
    for(int n=0;n<1000;++n){t+=n%90==0?period*2:period;missed.observe(t,period);check(!missed.enabled(t),"a90fps median cannot hide periodic missed production slots");}
    std::puts("Qualified native Wait: median/window plus1s entry, immediate mean/idle exit, no accumulated recovery and periodic-miss checks PASS");
}
void native_adaptive_transitions(bool d12) {
    native_contract_fixture_mode=true;native_adaptive_wait_fixture_mode=true;
    Fixture f(d12,true,{},false,true,false,2);f.unblock();f.throttled=false;
    std::vector<std::pair<unsigned,bool>> policies;
    std::vector<std::pair<unsigned,std::int64_t>> accepted;
    policies.reserve(2048);accepted.reserve(2048);
    std::atomic_bool observed_first_on{},observed_off_again{},observed_second_on{};
    f.diagnostic_work=[&](int stage,uint64_t seq,int64_t value){
        if(stage==1)accepted.emplace_back(unsigned(seq),value);
        if(stage==38) {
            const bool on=value!=0;policies.emplace_back(unsigned(seq),on);
            if(seq<=210 && on)observed_first_on.store(true,std::memory_order_release);
            if(seq>=211 && seq<=230 && !on && observed_first_on.load(std::memory_order_relaxed))
                observed_off_again.store(true,std::memory_order_release);
            if(seq>=241 && on && observed_off_again.load(std::memory_order_relaxed))
                observed_second_on.store(true,std::memory_order_release);
        }
    };
    auto chain=f.make_chain();std::vector<unsigned> expected;
    HANDLE source_timer=CreateWaitableTimerExW(nullptr,nullptr,0x2,TIMER_ALL_ACCESS);
    check(source_timer!=nullptr,"high resolution source timer");
    std::int64_t source_deadline{},second_fast_deadline{};
    bool second_fast_timeout{};
    for(unsigned n=0;;++n) {
        if(n==240)second_fast_deadline=ns()+6'000'000'000;
        if(n>=240 && ns()>=second_fast_deadline){second_fast_timeout=true;break;}
        if(n>=440 && observed_off_again.load(std::memory_order_acquire) &&
            observed_second_on.load(std::memory_order_acquire))break;
        const bool fast=(n>=20 && n<220) || n>=240;
        // Model periodic source arrivals, not a fresh sleep after GPU proof
        // and admission work. Each control/cadence phase starts a new timeline;
        // bounded transport ownership still regulates a producer that is late.
        if(n==0 || n==20 || n==210 || n==220 || n==230 || n==240)source_deadline=ns();
        source_deadline+=fast?6'000'000:16'000'000;
        if(const auto remaining=source_deadline-ns();remaining>0) {
            LARGE_INTEGER due{};due.QuadPart=-(remaining+99)/100;
            check(SetWaitableTimer(source_timer,&due,0,nullptr,nullptr,FALSE) && WaitForSingleObject(source_timer,1000)==WAIT_OBJECT_0,"source cadence timer");
        }
        if(n==210)xr_ok(f.transport->set_buffer_capacity(3,false),"disable OFXR during native lookahead");
        if(n==230)xr_ok(f.transport->set_buffer_capacity(2),"shrink during native normal policy");
        const auto value=40+(n%20)*7;expected.push_back(value);f.write(chain,value);
        f.begin_virtual();xr_ok(f.submit(chain,float(n)),"adaptive transition output");
        // Production Director regulates handoffs. Keep the producer independent
        // instead of measuring a serial source+native-readback loop as90fps.
        // Source-image leases and bounded admission still prevent reuse.
        if(!native_director_only_fixture_mode)f.wait_count(n+1);
    }
    f.wait_count(static_cast<unsigned>(expected.size()));
    CloseHandle(source_timer);
    xr_ok(f.transport->drain(),"adaptive transition drain");f.transport->stop();
    check(f.pixels==expected && f.real_ends==expected.size(),"adaptive policy preserves every exact input image across transitions");
    check(!f.cycle_waited && !f.cycle_begun,"adaptive stop balances an outstanding future Wait");
    bool first_on=false,off_again=false,second_on=false;
    for(const auto& [seq,on]:policies){if(seq<=20)check(!on,"slow startup remains native normal");
        if(seq>=211 && seq<=230)check(!on,"OFXR OFF must disable early Wait even with full source cadence");
        if(on)first_on=true;if(first_on && !on)off_again=true;if(off_again && on)second_on=true;}
    std::printf("Adaptive native %s receipts: first_on=%d off_again=%d second_on=%d policies=%zu exact_ends=%u\n",
                d12?"D12":"D11",first_on,off_again,second_on,policies.size(),f.real_ends.load());
    struct Phase {const char* name;unsigned first,last;};
    const std::array phases{Phase{"slow-start",1,20},Phase{"first-fast",21,210},
        Phase{"disabled-fast",211,220},Phase{"disabled-slow",221,230},
        Phase{"reenabled-slow",231,240},Phase{"second-fast",241,static_cast<unsigned>(expected.size())}};
    for(const auto& phase:phases) {
        unsigned on_count{},off_count{},first_on_seq{},last_on_seq{};
        for(const auto& [seq,on]:policies)if(seq>=phase.first && seq<=phase.last) {
            if(on){++on_count;if(!first_on_seq)first_on_seq=seq;last_on_seq=seq;}else ++off_count;
        }
        std::printf("  phase=%s seq=%u..%u on=%u off=%u first_on=%u last_on=%u\n",
                    phase.name,phase.first,phase.last,on_count,off_count,first_on_seq,last_on_seq);
        unsigned interval_count{},windows{},bad_mean{},bad_median{},idle_gaps{};
        std::int64_t minimum{},maximum{},sum{},worst_mean{},worst_median{},eligible_since{},longest_eligible{};
        for(std::size_t i=1;i<accepted.size();++i) {
            const auto [seq,at]=accepted[i];
            if(seq<phase.first || seq>phase.last)continue;
            const auto interval=at-accepted[i-1].second;
            if(!interval_count || interval<minimum)minimum=interval;
            maximum=std::max(maximum,interval);sum+=interval;++interval_count;
            if(interval>period*2)++idle_gaps;
            if(i<16)continue;
            std::array<std::int64_t,16> samples{};std::int64_t window_sum{};bool idle{};
            for(std::size_t j=0;j<samples.size();++j) {
                samples[j]=accepted[i-j].second-accepted[i-j-1].second;
                window_sum+=samples[j];idle=idle || samples[j]>period*2;
            }
            std::sort(samples.begin(),samples.end());
            const auto median=samples[7]+(samples[8]-samples[7])/2;
            const bool mean_ok=window_sum*99<=period*16*100;
            const bool median_ok=median>0 && median*(1'000'000'000-period)<1'000'000'000*period;
            ++windows;if(!mean_ok)++bad_mean;if(!median_ok)++bad_median;
            worst_mean=std::max(worst_mean,window_sum/16);worst_median=std::max(worst_median,median);
            if(!mean_ok || !median_ok || idle)eligible_since=0;
            else {
                if(!eligible_since)eligible_since=at;
                longest_eligible=std::max(longest_eligible,at-eligible_since);
            }
        }
        std::printf("    stage1 cadence intervals=%u min/mean/max=%.6f/%.6f/%.6fms windows16=%u bad_mean99=%u bad_median=%u idle_gaps=%u worst_mean16=%.6fms worst_median16=%.6fms longest_eligible=%.6fms\n",
                    interval_count,minimum/1e6,interval_count?sum/(1e6*interval_count):0.0,maximum/1e6,
                    windows,bad_mean,bad_median,idle_gaps,worst_mean/1e6,worst_median/1e6,longest_eligible/1e6);
    }
    if(!first_on || !off_again || !second_on || second_fast_timeout) {
        std::printf("  stage38 %s policies:",d12?"D12":"D11");
        for(std::size_t i=0;i<policies.size();++i) {
            if(i%20==0)std::printf("\n   ");
            std::printf(" %u:%u",policies[i].first,unsigned(policies[i].second));
        }
        std::printf("\n");
        for(const auto& [seq,at]:accepted)
            std::printf("  stage1 QPC %s seq=%u at=%lld\n",d12?"D12":"D11",seq,static_cast<long long>(at));
    }
    std::printf("  second-fast bounded timeout=%d inputs=%zu minimum=440\n",second_fast_timeout,expected.size());
    std::fflush(stdout);
    check(expected.size()>=440,"adaptive transitions must retain at least the original 440 exact inputs");
    check(!second_fast_timeout,"second fast phase must requalify within six seconds");
    check(first_on && off_again && second_on,"adaptive transport must execute normal/early/normal/early transitions");
    std::printf("Adaptive native %s transitions, capacity changes, exact GPU pixels and balanced cycles PASS\n",d12?"D12":"D11");
}
void native_controls(bool d12) {
    native_contract_fixture_mode=true;native_adaptive_wait_fixture_mode=true;
    Fixture f(d12,true,{},false,true,false,2,true);f.unblock();auto chain=f.make_chain();
    std::vector<unsigned> expected;
    for(unsigned n=0;n<24;++n) {
        if(n==8){xr_ok(f.transport->set_director_enabled(false),"switch to framework");xr_ok(f.transport->set_buffer_capacity(3),"grow future admission");}
        if(n==16){xr_ok(f.transport->set_buffer_capacity(2),"shrink future admission");xr_ok(f.transport->set_director_enabled(true),"switch to director");}
        const auto value=35+n*7;expected.push_back(value);f.write(chain,value);f.begin_virtual();
        xr_ok(f.submit(chain,float(n)),"submit across policy/capacity changes");f.wait_count(n+1);
    }
    xr_ok(f.transport->drain(),"control-change drain");f.transport->stop();
    check(f.pixels==expected && f.real_ends==24,"control changes retain every exact owned image");
    check(f.transport->buffer_capacity()==2 && f.transport->director_enabled(),"final controls match requested mode");
    check(!f.cycle_waited && !f.cycle_begun,"control changes leave no native cycle open");
    std::printf("Native lookahead %s control/capacity changes and exact pixels PASS\n",d12?"D12":"D11");
}
void native_nondraining_controls(bool adaptive=true) {
    native_contract_fixture_mode=true;native_adaptive_wait_fixture_mode=adaptive;
    Fixture f(true,true,{},false,true,false,2,true);auto chain=f.make_chain();f.write(chain,83);
    f.begin_virtual();xr_ok(f.submit(chain,1),"own frame while native End is held");f.wait_entered();
    std::promise<void> entered;auto signal=entered.get_future();
    auto update=std::async(std::launch::async,[&]{entered.set_value();
        auto r=f.transport->set_director_enabled(false);if(XR_SUCCEEDED(r))r=f.transport->set_buffer_capacity(3);return r;});
    signal.wait();const bool returned=update.wait_for(50ms)==std::future_status::ready;
    f.unblock();check(update.wait_for(2s)==std::future_status::ready,"control update eventually completes");
    xr_ok(update.get(),"future policy/admission changes");f.wait_count(1);xr_ok(f.transport->drain(),"control update drain");f.transport->stop();
    check(f.pixels==std::vector<unsigned>{83},"control update cannot discard or replace in-flight image");
    check(!f.cycle_waited && !f.cycle_begun,"control update balances native cycles");
    check(returned,"shared native transport controls must not drain accepted frames and create a producer pause");
    std::puts("Shared native transport: mode/buffer update returns with owned End held, exact pixels PASS");
}
void director_scope_and_pair_checks(bool d12) {
    native_contract_fixture_mode=true;native_adaptive_wait_fixture_mode=true;native_director_only_fixture_mode=true;
    Fixture f(d12,true,{},false,true,false,2,true);f.unblock();f.throttled=false;
    std::vector<unsigned> native,framework,expected;
    f.diagnostic_work=[&](int stage,uint64_t seq,int64_t) {
        if(stage==38)native.push_back(unsigned(seq));
        if(stage==28)framework.push_back(unsigned(seq));
    };
    const auto chain=f.make_chain();
    for(unsigned n=0;n<48;++n) {
        if(n==12)xr_ok(f.transport->set_director_enabled(false),"restore V819 Framework live");
        if(n==20)xr_ok(f.transport->set_buffer_capacity(3),"V819 Framework Buffer");
        if(n==28)xr_ok(f.transport->set_buffer_capacity(2),"V819 Framework normal");
        if(n==36)xr_ok(f.transport->set_director_enabled(true),"return to isolated Director");
        const auto value=35+n*3;expected.push_back(value);f.write(chain,value);f.begin_virtual();
        xr_ok(f.submit(chain,float(n)),"paired output through isolated routes");f.wait_count(n+1);
    }
    xr_ok(f.transport->drain(),"isolated route drain");f.transport->stop();
    check(f.pixels==expected && f.real_ends==48,"route changes retain all exact GPU images");
    check(native.size()==24 && framework.size()==24,"native Wait policy only on Director; Framework uses V819 branch");
    for(unsigned n=1;n<48;++n) {
        const bool same_director=(n<12 || n>36);
        if(same_director)check(f.handoffs[n]-f.handoffs[n-1]>=period-20'000,
            "normal Director must not burst a ready pair into one physical refresh");
    }
    check(!f.cycle_waited && !f.cycle_begun,"isolated route changes balance native cycles");
    std::printf("Director-only %s: V819 Framework normal/Buffer, no normal-mode bursts, exact images PASS\n",d12?"D12":"D11");
}
void rife_ready_clock_checks(bool d12,bool directed,std::size_t capacity) {
    native_contract_fixture_mode=true;native_adaptive_wait_fixture_mode=true;native_director_only_fixture_mode=true;
    Fixture f(d12,true,{},false,true,false,capacity,true);f.unblock();f.throttled=false;
    xr_ok(f.transport->set_director_enabled(directed),"RIFE selected delivery policy");
    f.transport->set_ready_clock(true);check(f.transport->ready_clock_enabled(),"RIFE ready-clock active");
    f.prediction_horizon_ns=period*3;f.prediction_age_limit=period+500'000;
    f.slow_image_wait_ms=20; // exceeds one90Hz interval, like a late RIFE copy
    const auto chain=f.make_chain();std::vector<unsigned> expected;
    for(unsigned n=0;n<8;++n){
        const auto value=35+n*7;expected.push_back(value);f.write(chain,value);f.begin_virtual();
        xr_ok(f.submit(chain,float(n)),"RIFE ready-clock source retained");f.wait_count(n+1);
    }
    xr_ok(f.transport->drain(),"RIFE ready-clock drain");f.transport->stop();
    check(f.pixels==expected && f.real_ends==8,"RIFE ready-clock preserves every exact GPU image");
    check(f.discarded_clocks==0,"RIFE preparation must not age and replace each native cycle");
    for(const auto& [seq,ready]:f.copy_ready_times){
        check(f.native_wait_entries.contains(seq),"every prepared image has a native cycle receipt");
        check(f.native_wait_entries.at(seq)>=ready,"RIFE native Wait started before this image copy completed");
    }
    check(f.copy_ready_times.size()==8,"all RIFE prepared images checked");
    check(!f.cycle_waited && !f.cycle_begun,"RIFE stop balances all native cycles");
    f.transport->set_ready_clock(false);check(!f.transport->ready_clock_enabled(),"ordinary OFXR clock policy restored");
    std::printf("RIFE ready clock %s %s capacity%zu:8exact outputs, zero age renewals, native Wait after copy PASS\n",
        d12?"D12":"D11",directed?"Director":"Framework",capacity);
}
void optical_tagged_clock_checks(bool directed) {
    native_contract_fixture_mode=true;native_adaptive_wait_fixture_mode=true;native_director_only_fixture_mode=true;
    Fixture f(true,true,{},false,true,false,3,true);f.unblock();f.throttled=false;
    xr_ok(f.transport->set_director_enabled(directed),"tagged optical selected delivery policy");
    f.transport->set_ready_clock(true);check(f.transport->ready_clock_enabled(),"tagged optical ready-clock active");
    f.prediction_horizon_ns=period*3;f.prediction_age_limit=period+500'000;
    f.slow_image_wait_ms=5; // visible copy work, within the native freshness window
    const auto chain=f.make_chain();std::vector<unsigned> expected;
    for(unsigned n=0;n<8;++n){
        const auto value=35+n*7;expected.push_back(value);f.write(chain,value);f.begin_virtual();
        f.transport->tag_next_end_for_source_batch(true);
        xr_ok(f.submit(chain,float(n)),"tagged optical ready-clock source retained");f.wait_count(n+1);
    }
    xr_ok(f.transport->drain(),"tagged optical ready-clock drain");f.transport->stop();
    check(f.pixels==expected && f.real_ends==8,"tagged optical ready-clock preserves every exact GPU image");
    check(f.discarded_clocks==0,"tagged optical preparation must not age and replace each native cycle");
    for(const auto& [seq,ready]:f.copy_ready_times){
        check(f.native_wait_entries.contains(seq),"every prepared image has a native cycle receipt");
        check(f.native_wait_entries.at(seq)<ready,"tagged optical Wait failed to overlap its own slow private image preparation");
    }
    check(f.copy_ready_times.size()==8,"all tagged optical prepared images checked");
    check(!f.cycle_waited && !f.cycle_begun,"tagged optical stop balances all native cycles");
    f.transport->set_ready_clock(false);check(!f.transport->ready_clock_enabled(),"ordinary OFXR clock policy restored");
    std::printf("Tagged optical clock %s: exact images, native Wait overlaps copy PASS\n",directed?"Director":"Framework");
}
void director_aged_cycle_checks(bool d12,bool corrected=true) {
    native_contract_fixture_mode=true;native_adaptive_wait_fixture_mode=true;native_director_only_fixture_mode=corrected;
    Fixture f(d12,true,{},false,true,false,2);f.unblock();f.throttled=false;
    f.prediction_horizon_ns=period*3;f.prediction_age_limit=period+500'000;
    f.slow_image_wait_ms=20;
    const auto chain=f.make_chain();std::vector<unsigned> expected;
    for(unsigned n=0;n<8;++n) {
        const auto value=35+n*7;expected.push_back(value);f.write(chain,value);f.begin_virtual();
        xr_ok(f.submit(chain,float(n)),"aged native cycle keeps its exact image");f.wait_count(n+1);
    }
    xr_ok(f.transport->drain(),"aged native cycle drain");f.transport->stop();
    check(f.pixels==expected && f.real_ends==8,"renewing aged native cycles cannot discard accepted frames");
    check(f.discarded_clocks>=8,"long GPU preparation renews a cycle even with future display prediction");
    check(!f.cycle_waited && !f.cycle_begun,"aged-cycle recovery balances all real cycles");
    std::printf("Director-only %s: long preparation, future prediction, renewed native cycles and exact GPU images PASS\n",d12?"D12":"D11");
}
void director_normal_capacity_checks(bool d12) {
    native_contract_fixture_mode=true;native_adaptive_wait_fixture_mode=true;native_director_only_fixture_mode=true;
    Fixture f(d12,true,{},false,true,false,2,true);
    check(f.transport->buffer_capacity()==3,"Director Normal has independent current, prepared and producer credits");
    auto chain=f.make_chain();std::vector<unsigned> expected;
    for(unsigned n=1;n<=3;++n){expected.push_back(n*40);f.write(chain,n*40);f.begin_virtual();xr_ok(f.submit(chain,float(n)),"three Normal credits accepted with the first End held");}
    f.wait_entered();
    std::atomic_bool attempted{};
    auto fourth=std::async(std::launch::async,[&]{attempted=true;f.write(chain,160);f.begin_virtual();return f.submit(chain,4);});
    while(!attempted)std::this_thread::yield();
    const auto blocked=fourth.wait_for(30ms);
    f.unblock();check(fourth.wait_for(3s)==std::future_status::ready,"retiring native delivery wakes bounded producer");xr_ok(fourth.get(),"fourth Normal delivery admitted");
    check(blocked==std::future_status::timeout,"Normal remains bounded to three owned delivery credits");
    f.wait_count(4);expected.push_back(160);
    xr_ok(f.transport->drain(),"Normal bounded delivery drain");
    check(f.pixels==expected,"Normal three credits preserve every exact GPU image in order");
    xr_ok(f.transport->set_director_enabled(false),"switch Normal to Framework");
    check(f.transport->buffer_capacity()==2,"Framework recovers its requested two-credit Normal mode");
    xr_ok(f.transport->set_buffer_capacity(3),"Framework Buffer still selects three");
    check(f.transport->buffer_capacity()==3,"Framework Buffer retains three credits");
    xr_ok(f.transport->set_buffer_capacity(2),"Framework Normal restored");
    xr_ok(f.transport->set_director_enabled(true),"return to Director Normal");
    check(f.transport->buffer_capacity()==3,"Director minimum is independent of Buffer checkbox");
    xr_ok(f.transport->set_buffer_capacity(3),"Director Buffer enables the extra reserve credit");
    check(f.transport->buffer_capacity()==4,"Director Buffer adds a fourth independent delivery credit");
    xr_ok(f.transport->set_buffer_capacity(2),"Director Normal keeps throughput when Buffer clears");
    check(f.transport->buffer_capacity()==3,"clearing Buffer must not remove a needed Director credit");
    f.transport->stop();check(!f.cycle_waited && !f.cycle_begun,"Normal controls leave all native cycles balanced");
    std::printf("Director Normal %s: three bounded credits, exact GPU images, Framework2/3 restored PASS\n",d12?"D12":"D11");
}
void director_buffer_capacity_checks(bool d12) {
    native_contract_fixture_mode=true;native_adaptive_wait_fixture_mode=true;native_director_only_fixture_mode=true;
    Fixture f(d12,true,{},false,true,false,3,true);
    check(f.transport->buffer_capacity()==4,"Director Buffer owns one more credit than Normal");
    auto chain=f.make_chain();std::vector<unsigned> expected;
    for(unsigned n=1;n<=4;++n){expected.push_back(n*40);f.write(chain,n*40);f.begin_virtual();xr_ok(f.submit(chain,float(n)),"four Buffer credits while native End held");}
    f.wait_entered();
    std::atomic_bool attempted{};
    auto fifth=std::async(std::launch::async,[&]{attempted=true;f.write(chain,200);f.begin_virtual();return f.submit(chain,5);});
    while(!attempted)std::this_thread::yield();
    const auto blocked=fifth.wait_for(30ms);f.unblock();
    check(fifth.wait_for(3s)==std::future_status::ready,"retiring one Buffer delivery wakes producer");
    xr_ok(fifth.get(),"fifth Buffer delivery admitted");
    check(blocked==std::future_status::timeout,"Buffer is bounded to four owned outputs");
    f.wait_count(5);xr_ok(f.transport->drain(),"Buffer four-credit drain");expected.push_back(200);
    check(f.pixels==expected,"four Buffer credits preserve exact independent GPU images");
    xr_ok(f.transport->set_buffer_capacity(2),"Buffer off restores Normal");
    check(f.transport->buffer_capacity()==3,"Buffer off keeps Normal three credits");
    f.transport->stop();check(!f.cycle_waited && !f.cycle_begun,"Buffer leaves native calls balanced");
    std::printf("Director Buffer %s: four bounded credits, fifth blocks, exact ordered images PASS\n",d12?"D12":"D11");
}
void queue_priority_policy() {
    D3D12_COMMAND_QUEUE_DESC original{};original.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;original.NodeMask=1;
    std::vector<int> attempts;
    auto create=[&](bool reject_high,bool reject_all) {
        attempts.clear();return xrfg::create_private_delivery_queue(original,true,[&](const D3D12_COMMAND_QUEUE_DESC& desc)->HRESULT {
            check(desc.Type==original.Type && desc.Flags==original.Flags && desc.NodeMask==original.NodeMask,"priority choice preserves binding queue descriptor");
            attempts.push_back(desc.Priority);
            return reject_all || (reject_high && desc.Priority==D3D12_COMMAND_QUEUE_PRIORITY_HIGH)?E_FAIL:S_OK;
        });
    };
    ok(create(false,false),"supported priority queue");check(attempts==std::vector<int>{100},"deadline delivery requests HIGH once");
    ok(create(true,false),"rejected priority fallback");check(attempts==std::vector<int>({100,0}),"priority rejection retries original dedicated queue");
    check(FAILED(create(true,true)) && attempts==std::vector<int>({100,0}),"both queue failures propagate rather than alias producer queue");
    attempts.clear();ok(xrfg::create_private_delivery_queue(original,false,[&](const D3D12_COMMAND_QUEUE_DESC& desc)->HRESULT{attempts.push_back(desc.Priority);return S_OK;}),"unsupported priority uses original descriptor");
    check(attempts==std::vector<int>{0},"unsupported HIGH is not requested");
    original.Priority=D3D12_COMMAND_QUEUE_PRIORITY_GLOBAL_REALTIME;
    ok(create(false,false),"retain already higher priority");check(attempts==std::vector<int>{10000},"never lower inherited priority or introduce realtime from normal");
    std::puts("Final delivery priority: supported HIGH, descriptor preservation, original dedicated fallback, failure propagation PASS");
}
}
#include "private_overlay_destroy_fixture.inc"
#include "rife_handoff_fixture.inc"
#include "private_queued_publication_tests.inc"
#include "aer_optical_handoff_fixture.inc"
static int rife_aer_handoff_test(int argc,char** argv) {
    if(argc>1 && std::string_view(argv[1])=="rife-aer-handoff") {rife_handoff_matrix(true);return 0;}
    return -1;
}
void independent_residence_accounting_test(bool handoff) {
    independent_fixture_mode=true;independent_fixture_buffer=0;
    independent_fixture_binding_queue_handoff=handoff;
    Fixture f(true,true,{},false,true,false,8);f.unblock();
    const auto chain=f.make_chain();std::int64_t smooth=0;
    for(unsigned n=0;n<5;++n) {
        f.write(chain,80+n);f.begin_virtual();
        if(n<4)f.transport->set_next_independent_deadline(ns()+period*4,false,{n*period,true,true});
        else f.transport->set_next_independent_deadline(ns()+period*4);
        auto receipt=std::make_shared<xrfg::InterfaceDeliveryReceipt>(false);
        xr_ok(f.submit(chain,float(n+1),XR_NULL_HANDLE,receipt),"scoped accounting packet admission");
        xr_ok(f.transport->drain(),"scoped accounting packet drain");
        check(receipt->outcome==1,"accounting change expired fresh pixels");
        if(n<4) {
            for(unsigned retry=0;retry<200 && f.residence_sample_count.load(std::memory_order_acquire)<n+1;++retry)
                std::this_thread::sleep_for(1ms);
            check(f.residence_samples.size()==n+1,"scoped accounting diagnostic missing");
            check(f.spacing_samples.size()==n+1 && f.spacing_samples.back()[1]>=0,
                "source-owned output spacing protection lost at native admission");
            const auto sample=f.residence_samples.back();
            check(sample[2]==(n*period),"explicit scheduled batch offset lost at private admission");
            const auto age=xrfg::independent_queue_residence(sample[1],0,period,sample[2]);
            smooth=smooth?smooth+(age-smooth)/16:age;
            check(f.transport->independent_load().ready_residence==smooth,"presenter used raw batch waiting as excess queue residence");
        } else check(f.residence_samples.size()==4 && f.spacing_samples.size()==4,
            "default packet inherited previous scoped recovery/spacing metadata");
    }
    check(f.pixels==std::vector<unsigned>({80,81,82,83,84}) && f.positions==std::vector<float>({1,2,3,4,5}),
        "accounting changed ordered native pixels or projection poses");
    xr_ok(f.transport->destroy_swapchain(chain),"accounting chain cleanup");
    std::puts("INDEPENDENT_BATCH_ACCOUNTING actual D12 endpoint: explicit first/later slot offsets, exact normalized EWMA, default metadata clears; native pixels/poses unchanged PASS");
}
void independent_window_test(bool d12,bool early_due=false) {
    const auto saved_period=period;period=50'000'000;
    independent_fixture_mode=true;independent_fixture_buffer=0;
    Fixture f(d12,true,[](unsigned){return int(period*3/4/1000);},false,true,false,8,false);
    auto chain=f.make_chain();f.unblock();
    XrFrameState initial_prediction{XR_TYPE_FRAME_STATE};
    xr_ok(f.transport->predict_frame(&initial_prediction),"application requests initial Independent delivery window");
    std::int64_t window{};
    {std::unique_lock lock(f.mutex);
     check(f.changed.wait_for(lock,1s,[&] {
         std::scoped_lock protocol(f.protocol);
         if(f.cycle_begun)window=std::min(f.begun_prediction-epoch,f.begun_wait_return+period);
         return window>ns()+period*9/10;
     }),"fixture must enter the beginning of a granted native delivery window");}
    const auto ready_at=ns()+5'000'000;while(ns()<ready_at)YieldProcessor();
    f.write(chain,90);f.begin_virtual();
    auto receipt=std::make_shared<xrfg::InterfaceDeliveryReceipt>(false);
    if(early_due)check(window>ns()+period*7/10,"owner-case fixture lost its early arrival window");
    const auto due=early_due?ns()+period/5:window-180'000;
    f.transport->set_next_independent_deadline(due);
    xr_ok(f.submit(chain,7,XR_NULL_HANDLE,receipt),"mid-window source admission");
    xr_ok(f.transport->drain(),"mid-window source completion");
    check(receipt->outcome==1 && receipt->entered_ns<window && receipt->entered_ns>window-period,
        "usable mid-window image was discarded or deferred to a later native cycle");
    if(early_due)check(receipt->entered_ns<due,"owner before-due example was not delivered before its actual deadline");
    check(f.pixels==std::vector<unsigned>{90} && f.positions==std::vector<float>{7},"mid-window pixels/pose changed");
    for(int i=0;i<500 && !f.replayed_ends;++i)std::this_thread::sleep_for(1ms);
    check(f.replayed_ends>0 && f.real_ends==1 && f.transport->independent_load().reserve==0,
        "idle heartbeat inflated fresh image count or learned reserve");
    xr_ok(f.transport->destroy_swapchain(chain),"destroy owner while cached heartbeat metadata exists");
    const auto before=f.replayed_ends.load();std::this_thread::sleep_for(100ms);
    check(f.replayed_ends==before,"cached heartbeat used a destroyed native swapchain");
    f.transport->stop();independent_fixture_mode=false;period=saved_period;
    std::printf("Independent %s: mid-window arrival/early_due=%d/None0/exact heartbeat/owner destruction PASS\n",d12?"D12":"D11",early_due);
}
// Match r19's lost packet 4070: the native copy is already submitted,
// but its CPU descriptor becomes available inside the final 1ms of the window.
// The old empty-queue cutoff consumes a later cycle and expires the midpoint.
void independent_late_guided_window_test() {
    const auto saved_period=period;period=50'000'000;
    independent_fixture_mode=independent_fixture_late_readiness=true;
    independent_fixture_buffer=0;
    for(unsigned factor:{2U,3U})for(unsigned output=0;output<factor-1;++output) {
        Fixture f(true,true,[](unsigned){return int(period/10/1000);},false,true,false,8,false);
        f.throttled=false;f.prediction_horizon_ns=period;
        auto chain=f.make_chain();f.unblock();
        std::promise<std::int64_t> owned_window;auto acquired_window=owned_window.get_future();
        std::atomic_bool window_claimed{},continue_begin{};
        f.begin_callback=[&](unsigned) {
            if(!f.real_ends || window_claimed)return;
            std::int64_t granted{};
            {std::scoped_lock protocol(f.protocol);granted=std::min(f.begun_prediction-epoch,f.begun_wait_return+period);}
            if(granted<=ns()+2'500'000)return;
            window_claimed=true;owned_window.set_value(granted);
            while(!continue_begin)YieldProcessor();
        };
        // Pimax-style fast Wait (<P/2), after a real native handoff seeds
        // the established delivery grid. The first-window bypass would hide
        // the early-cutoff defect by entering another native cycle at once.
        f.write(chain,40);f.begin_virtual();xr_ok(f.submit(chain,16),"seed guided native cadence");
        xr_ok(f.transport->drain(),"seed guided cadence retirement");
        f.write(chain,93);
        check(acquired_window.wait_for(1s)==std::future_status::ready,"late guide test owns the native window");
        const auto window=acquired_window.get();continue_begin=true;
        const auto ready_at=window-900'000;
        f.diagnostic_work=[&](int stage,std::uint64_t,std::int64_t){if(stage==13)while(ns()<ready_at)YieldProcessor();};
        f.begin_virtual();
        f.transport->set_next_independent_deadline(window-period/3,false,{output*period,true,true,false});
        auto receipt=std::make_shared<xrfg::InterfaceDeliveryReceipt>(true);
        xr_ok(f.submit(chain,17,XR_NULL_HANDLE,receipt),"late guided source");
        xr_ok(f.transport->drain(),"late guided drain");
        check(receipt->outcome==1 && receipt->entered_ns>=ready_at && receipt->entered_ns<window-250'000,
            "late guided ready image missed its already-granted native window");
        check(f.pixels==std::vector<unsigned>({40,93}) && f.positions==std::vector<float>({16,17}),"late guided image/pose changed");
        check(f.transport->independent_load().reserve==0,"late guided handoff added expiry allowance");
        f.transport->stop();f.diagnostic_work={};f.begin_callback={};
        xr_ok(f.transport->destroy_swapchain(chain),"late guided chain cleanup");
        std::printf("LATE_GUIDED_WINDOW factor=%u output=%u same-window pixels/pose; original final guard; zero reserve PASS\n",factor,output);
    }
    independent_fixture_mode=independent_fixture_late_readiness=false;period=saved_period;
}
void independent_clean_admission_test(bool d12) {
    const auto saved_period=period;
    period=11'111'111;
    independent_fixture_mode=true;
    Fixture f(d12,true,{},false,true,false,8,false);
    auto chain=f.make_chain();f.transport->set_clean_bypass(true);
    f.write(chain,91);f.begin_virtual();xr_ok(f.submit(chain,1),"independent clean first input");f.wait_entered();
    auto next=std::async(std::launch::async,[&]{XrFrameState prediction{XR_TYPE_FRAME_STATE};
        return f.transport->wait_frame(nullptr,&prediction);});
    const bool blocked=next.wait_for(40ms)==std::future_status::timeout;
    f.unblock();check(next.wait_for(2s)==std::future_status::ready,"independent native delivery releases next clean Wait");
    xr_ok(next.get(),"independent clean Wait after previous native output");
    xr_ok(f.transport->begin_frame(nullptr),"independent clean second Begin");f.write(chain,92);
    xr_ok(f.submit(chain,2),"independent clean second input");f.wait_count(2);
    xr_ok(f.transport->drain(),"independent clean admission drain");
    xr_ok(f.transport->destroy_swapchain(chain),"independent clean admission destroy");
    f.transport->stop();
    independent_fixture_mode=false;period=saved_period;
    check(blocked,"independent all-off backpressure belongs before next game render");
    check(f.pixels==std::vector<unsigned>({91,92}),"independent clean admission keeps exact FIFO images");
}
void independent_clean_subcap_admission_test(bool d12) {
    const auto saved_period=period;
    period=11'111'111;
    independent_fixture_mode=true;
    Fixture f(d12,true,{},false,true,false,8,false);
    auto chain=f.make_chain();f.transport->set_clean_bypass(true);
    // Deliver one initial frame so startup wait is distinguished from steady-state sub-cap starvation.
    f.unblock();
    f.write(chain,90);f.begin_virtual();xr_ok(f.submit(chain,0),"independent clean subcap warmup input");
    f.wait_count(1);
    const auto idle_before=f.transport->independent_load().idle;
    const auto idle_deadline=std::chrono::steady_clock::now()+2s;
    while(f.transport->independent_load().idle==idle_before && std::chrono::steady_clock::now()<idle_deadline)
        std::this_thread::sleep_for(5ms);
    check(f.transport->independent_load().idle>idle_before,"independent clean subcap observed idle native delivery");
    // Park the next delivered frame inside real.end() so pending stays at 1.
    {std::scoped_lock lock(f.mutex);f.block_end=true;f.end_entered=false;}
    f.write(chain,91);f.begin_virtual();xr_ok(f.submit(chain,1),"independent clean subcap first input");f.wait_entered();
    // While sub-cap starved, a second frame must be admitted without stalling at pending==1.
    auto second_wait=std::async(std::launch::async,[&]{XrFrameState prediction{XR_TYPE_FRAME_STATE};
        return f.transport->wait_frame(nullptr,&prediction);});
    check(second_wait.wait_for(200ms)==std::future_status::ready,"independent clean subcap overlaps second frame");
    xr_ok(second_wait.get(),"independent clean subcap second Wait");
    xr_ok(f.transport->begin_frame(nullptr),"independent clean subcap second Begin");
    f.write(chain,92);xr_ok(f.submit(chain,2),"independent clean subcap second input");
    // Below cap the game is never held by our queue, even with two frames pending.
    auto third_wait=std::async(std::launch::async,[&]{XrFrameState prediction{XR_TYPE_FRAME_STATE};
        return f.transport->wait_frame(nullptr,&prediction);});
    check(third_wait.wait_for(200ms)==std::future_status::ready,"independent clean subcap never holds the game at pending==2");
    xr_ok(third_wait.get(),"independent clean subcap third Wait");
    xr_ok(f.transport->begin_frame(nullptr),"independent clean subcap third Begin");
    f.write(chain,93);xr_ok(f.submit(chain,3),"independent clean subcap third input");
    std::this_thread::sleep_for(50ms); // let 92 and 93 both become prepared behind 91
    f.unblock();
    f.wait_count(3);
    std::this_thread::sleep_for(30ms);
    xr_ok(f.transport->drain(),"independent clean subcap drain");
    xr_ok(f.transport->destroy_swapchain(chain),"independent clean subcap destroy");
    f.transport->stop();
    independent_fixture_mode=false;period=saved_period;
    // Mailbox: 92 was superseded by the newer 93; delivered images stay ordered.
    check(f.pixels==std::vector<unsigned>({90,91,93}),"independent clean subcap delivers the newest frame and retires the superseded one");
}
void independent_clean_source_test(bool d12) {
    const auto saved_period=period;
    period=11'111'111;
    independent_fixture_mode=true;
    Fixture f(d12,true,{},false,true,false,8,false);
    f.unblock();
    f.transport->set_clean_bypass(true);
    const auto chain=f.make_chain();
    std::array<std::atomic<XrTime>,3> source_times{};
    f.inspect_layers=[&](const XrFrameEndInfo* info) {
        const auto* projection=reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[0]);
        const auto identity=static_cast<unsigned>(projection->views[0].pose.position.x);
        check(identity>0 && identity<=source_times.size(),"clean source pose identity");
        check(info->displayTime>source_times[identity-1].load(),
            "clean delivery/replay uses native prediction despite stale source time, preserving source pose");
    };
    for(unsigned n=1;n<=3;++n) {
        XrFrameState predicted{XR_TYPE_FRAME_STATE};
        xr_ok(f.transport->wait_frame(nullptr,&predicted),"clean Independent source Wait");
        xr_ok(f.transport->begin_frame(nullptr),"clean Independent source Begin");
        f.write(chain,n*40);
        source_times[n-1]=predicted.predictedDisplayTime-static_cast<XrTime>(n)*10*period;
        XrCompositionLayerProjectionView view{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        view.pose.orientation.w=1;view.pose.position.x=static_cast<float>(n);
        view.subImage.swapchain=chain;view.subImage.imageRect.extent={1,1};
        XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        projection.space=reinterpret_cast<XrSpace>(9);projection.viewCount=1;projection.views=&view;
        const XrCompositionLayerBaseHeader* layer=reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);
        XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
        end.displayTime=source_times[n-1];end.environmentBlendMode=XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        end.layerCount=1;end.layers=&layer;
        xr_ok(f.transport->end_frame(&end),"clean Independent exact source submission");
        f.wait_count(n);
        std::this_thread::sleep_for(30ms); // producer slower than headset refresh
    }
    xr_ok(f.transport->drain(),"clean Independent drain");
    check(f.pixels==std::vector<unsigned>({40,80,120}) && f.positions==std::vector<float>({1,2,3}),
        "clean Independent source pixels and poses remain ordered");
    const auto active_replays=f.replayed_ends.load();
    check(active_replays<=1,"clean active subcap gameplay avoids full-rate idle replays");
    const auto heartbeat_deadline=std::chrono::steady_clock::now()+1500ms;
    while(f.replayed_ends.load()<=active_replays && std::chrono::steady_clock::now()<heartbeat_deadline)
        std::this_thread::sleep_for(10ms);
    check(f.replayed_ends.load()>active_replays,"clean stalled producer still sends keep-alive replay to retain scene");
    xr_ok(f.transport->destroy_swapchain(chain),"clean Independent source destroy");
    f.transport->stop();
    independent_fixture_mode=false;period=saved_period;
}
void independent_grid_test(bool d12) {
    const auto saved_period=period;period=11'111'111;
    independent_fixture_mode=true;independent_fixture_begin_work=200'000;
    Fixture f(d12,true,{},false,true,false,8,false);f.unblock();
    constexpr unsigned count=64;
    for(unsigned i=0;i<count;++i) {
        const auto chain=f.make_chain();f.begin_virtual();f.write(chain,40+i);
        // Only the penultimate native packet is a tagged first synthetic.
        // These submissions have no telemetry receipt or overlay.
        if(i+2==count)f.transport->set_next_independent_deadline(0,true);
        xr_ok(f.submit(chain,float(i)),"absolute grid queued source");
    }
    f.wait_count(count);xr_ok(f.transport->drain(),"absolute grid native drain");
    const auto head=f.transport->independent_load().pair_head;
    f.transport->stop();
    check(f.handoffs.size()==count && f.positions.size()==count,"absolute grid lost or invented native images");
    check(head.ready>0 && head.entered>=head.ready && head.entered<=f.handoffs[count-2] &&
        head.entered>f.handoffs[count-3],"source phase did not retain the tagged native handoff");
    for(unsigned i=0;i<count;++i)check(f.positions[i]==float(i) && f.pixels[i]==40+i,"absolute grid changed FIFO image/pose");
    const auto mean=double(f.handoffs.back()-f.handoffs.front())/(count-1);
    std::printf("Independent %s absolute grid mean=%.6fms physical=%.6fms overhead=200us\n",d12?"D12":"D11",mean/1e6,period/1e6);
    check(std::abs(mean-period)<80'000,"native entry overhead accumulated into the absolute physical cadence");
    for(std::size_t i=1;i<f.handoffs.size();++i)check(f.handoffs[i]-f.handoffs[i-1]>=period/2,"absolute grid made an adjacent catch-up burst");
    independent_fixture_begin_work=0;independent_fixture_mode=false;period=saved_period;
}
void independent_paced_wait_test() {
    independent_fixture_mode=true;
    Fixture f(true,true,[](unsigned){return int(period*3/4/1000);},false,true,false,8,false);
    f.unblock();std::vector<XrSwapchain> chains;
    for(unsigned i=0;i<4;++i){auto chain=f.make_chain();chains.push_back(chain);f.begin_virtual();f.write(chain,40+20*i);xr_ok(f.submit(chain,float(i)),"paced native admission");}
    f.wait_count(4);xr_ok(f.transport->drain(),"paced native drain");
    auto leads=f.native_wait_to_end;std::sort(leads.begin(),leads.end());
    check(leads.size()==4 && leads[2]<period/8,"native Wait completion inherited an unconditional physical-period hold");
    check(f.transport->independent_load().reserve==0,"regular native Wait learned an artificial reserve");
    f.transport->stop();independent_fixture_mode=false;
    std::puts("Independent throttled native Wait: immediate End/no unconditional period/no reserve PASS");
}
void independent_d11_pair_copies_test(bool pipelined) {
    independent_fixture_mode=true;
    independent_fixture_d11_delivery=pipelined;
    independent_fixture_binding_queue_handoff=pipelined;
    Fixture f(false,true,{},false,true,false,8,false,pipelined);
    const auto first=f.make_chain(),second=f.make_chain(),bypass=f.make_chain();
    std::promise<void> reached_completion, release_completion, second_copy, bypass_copy;
    auto reached=reached_completion.get_future();
    auto release=release_completion.get_future().share();
    auto second_submitted=second_copy.get_future();
    auto bypass_submitted=bypass_copy.get_future();
    f.diagnostic_work=[&](int stage,std::uint64_t sequence,std::int64_t) {
        if(stage==14 && sequence==1) {
            reached_completion.set_value();
            release.wait();
        }
        if(stage==90 && sequence==2)
            check(false,"binding-context publication cannot overtake a deferred predecessor");
        if(stage==13 && sequence==2)second_copy.set_value();
        if(stage==13 && sequence==3)bypass_copy.set_value();
    };
    f.unblock();
    using Copy=xrfg::IndependentD3D11Copy;
    const auto submit=[&](XrSwapchain chain,unsigned value,Copy copy) {
        f.write(chain,value);
        f.begin_virtual();
        f.transport->set_next_independent_deadline(0,false,{},copy);
        xr_ok(f.submit(chain,float(value)),"submit D3D11 copy overlap input");
    };
    submit(first,21,Copy::deferred_completion);
    check(reached.wait_for(2s)==std::future_status::ready,"first D3D11 copy reached the completion gate");
    submit(second,42,Copy::binding_context);
    submit(bypass,63,Copy::synchronous);
    const auto ready=pipelined?std::future_status::ready:std::future_status::timeout;
    check(second_submitted.wait_for(pipelined?2s:100ms)==ready,
        "the second D3D11 copy must submit while the first completion is held");
    if(pipelined)check(bypass_submitted.wait_for(2s)==std::future_status::ready,
        "an unflagged submission must retain its place behind older copies");
    check(f.native_releases==0 && f.real_ends==0,"no native release while the first completion is held");
    release_completion.set_value();
    f.wait_count(3);
    xr_ok(f.transport->drain(),"drain D3D11 copy overlap outputs");
    check(f.pixels==std::vector<unsigned>({21,42,63}),"exact FIFO pixels across a copy-policy transition");
    f.transport->stop();
    independent_fixture_binding_queue_handoff=false;
    independent_fixture_d11_delivery=false;
    independent_fixture_mode=false;
}
void independent_osr_content_test(bool d12) {
    independent_fixture_mode=true;
    Fixture f(d12,true,[](unsigned){return int(period/2/1000);},false,true,false,8,false);
    f.osr_content_timestamps=true;f.expected_views=2;f.prediction_horizon_ns=period;f.unblock();
    const std::array<XrSwapchain,2> eyes{f.make_chain(),f.make_chain()};
    std::array<XrTime,8> pose_times{};
    std::atomic<XrTime> expected_drift_nudge{};
    f.inspect_layers=[&](const XrFrameEndInfo* info) {
        const auto* projection=reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[0]);
        const auto identity=static_cast<unsigned>(projection->views[0].pose.position.x);
        check(identity>=1 && identity<=pose_times.size(),"OSR stereo source identity survives native copying");
        const auto expected_time=(identity==6 && expected_drift_nudge.load()>0)?expected_drift_nudge.load():pose_times[identity-1];
        if(info->displayTime!=expected_time)std::fprintf(stderr,
            "OSR timestamp mismatch: source=%u native=%lld expected=%lld delta=%.6fms\n",
            identity,info->displayTime,expected_time,(info->displayTime-expected_time)/1e6);
        check(info->displayTime==expected_time,
            "native End must preserve the exact timestamp used to reconstruct both OSR eyes (or nudge sub-ms drift past prev wait)");
    };
    const auto submit=[&](unsigned identity,XrTime pose_time) {
        f.begin_virtual();f.write(eyes[0],40+identity);f.write(eyes[1],100+identity);
        pose_times[identity-1]=pose_time;
        std::array<XrCompositionLayerProjectionView,2> views{};
        for(unsigned eye=0;eye<2;++eye) {
            views[eye].type=XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
            views[eye].pose.orientation.w=1;views[eye].pose.position.x=float(identity);
            views[eye].subImage.swapchain=eyes[eye];views[eye].subImage.imageRect.extent={1,1};
        }
        XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        projection.space=reinterpret_cast<XrSpace>(9);projection.viewCount=2;projection.views=views.data();
        const auto* layer=reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);
        XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};end.displayTime=pose_time-123'456;
        end.environmentBlendMode=XR_ENVIRONMENT_BLEND_MODE_OPAQUE;end.layerCount=1;end.layers=&layer;
        f.transport->set_next_end_content_time(pose_time);
        f.transport->set_next_independent_deadline(0, identity == 1);
        xr_ok(f.transport->end_frame(&end),"submit timestamped OSR stereo through the actual private endpoint");
    };
    for(unsigned identity=1;identity<=3;++identity) {
        submit(identity,epoch+ns()+2*period);
        f.wait_count(identity);
        if(identity==1)std::this_thread::sleep_for(3*std::chrono::nanoseconds(period));
    }
    xr_ok(f.transport->drain(),"OSR timestamped stereo drain");
    check(f.transport->last_native_display_time()==f.last_osr_native_prediction.load(),
        "OSR grid anchor remains the actual native cycle, independently of the content time");
    const auto pair_head = f.transport->independent_load().pair_head;
    check(pair_head.entered > 0 && pair_head.ready > 0,
        "the timestamped OSR packet also contributes its Independent pair-head timing");
    check(f.replayed_ends==0,"an idle OSR source cannot be replayed with a different pose timestamp");
    const auto expired=f.transport->independent_load().expired;
    submit(4,pose_times[0]);
    xr_ok(f.transport->drain(),"stale OSR pose retires without relabelling its pixels");
    check(f.real_ends==3 && f.transport->independent_load().expired==expired+1,
        "an inadmissible old OSR pose is discarded before native End");
    // A fresh OSR frame reconstructed for the previous native prediction slot
    // (slightly earlier by sub-ms oscillator drift) is still +1 period ahead of
    // last_end_display and within 1 period of the current prediction: it must
    // NOT be discarded as stale_pose.
    std::this_thread::sleep_for(3*std::chrono::nanoseconds(period));
    submit(5,epoch+ns()); // > pose_times[2], ~1 period behind its native prediction
    f.wait_count(4);
    xr_ok(f.transport->drain(),"1-period-behind OSR pose delivers cleanly");
    const auto prev_native_pred=f.last_osr_native_prediction.load();
    const auto expired_before_drift=f.transport->independent_load().expired;
    // SteamVR rejects displayTime <= prev_wait_prediction with XR_ERROR_TIME_INVALID (-30);
    // verify 5us sub-ms drift is nudged to prev_native_pred + 1 rather than dropped or refused.
    expected_drift_nudge.store(prev_native_pred+1);
    submit(6,prev_native_pred-5'000);
    f.wait_count(5);
    xr_ok(f.transport->drain(),"sub-ms oscillator drift below last_wait_prediction nudges past SteamVR floor");
    check(f.transport->independent_load().expired==expired_before_drift,
        "oscillator-drifted fresh OSR frame did not trip stale_pose expiry");
    // Also verify native_slot_anchor advances across idle cycles.
    const auto anchor_before_idle=f.transport->native_slot_anchor();
    std::this_thread::sleep_for(3*std::chrono::nanoseconds(period));
    const auto anchor_after_idle=f.transport->native_slot_anchor();
    check(anchor_after_idle.last_display_time>anchor_before_idle.last_display_time,
        "native_slot_anchor advances across idle cycles so OSR does not snap against a stale anchor");
    f.refuse_end_call=6;f.refused_end_result=XR_ERROR_TIME_INVALID;
    submit(7,epoch+ns()+2*period);f.wait_count(6);
    xr_ok(f.transport->drain(),"a refused OSR timestamp closes one native cycle without stopping the session");
    submit(8,epoch+ns()+2*period);f.wait_count(7);
    xr_ok(f.transport->drain(),"fresh OSR pose recovers after stale input and a native timestamp refusal");
    f.transport->stop();
    check(f.pixels==std::vector<unsigned>({41,42,43,45,46,47,48}) &&
        f.right_pixels==std::vector<unsigned>({101,102,103,105,106,107,108}),
        "both OSR eye images retain FIFO identity across a gap, drift, and stale-pose rejection");
    independent_fixture_mode=false;
    std::puts(d12?"Independent D12 OSR exact pose timestamps, idle, stale rejection and recovery PASS":
        "Independent D11 OSR exact pose timestamps, idle, stale rejection and recovery PASS");
}
void independent_auto_buffer_test(bool d12) {
    const auto saved_period=period;period=50'000'000;
    independent_fixture_mode=true;independent_fixture_auto=true;
    independent_fixture_buffer=0; // legacy None must not disable production Auto
    Fixture f(d12,true,[](unsigned){return int(period*3/4/1000);},false,true,false,8,false);
    auto chain=f.make_chain();f.unblock();
    check(f.transport->independent_load().reserve==0,"automatic route starts without extra latency");
    for(unsigned i=0;i<6;++i) {
        f.write(chain,60+i);f.begin_virtual();
        auto receipt=std::make_shared<xrfg::InterfaceDeliveryReceipt>(i%2==0);
        f.transport->set_next_independent_deadline(ns()-period);
        xr_ok(f.submit(chain,float(i+1),XR_NULL_HANDLE,receipt),"auto late packet admission");
        xr_ok(f.transport->drain(),"auto late packet retirement");
        check(receipt->outcome.load()!=0,"auto never leaves an accepted receipt unresolved");
        check(f.transport->independent_load().reserve<=4*period,"auto reserve is bounded");
    }
    for(int i=0;i<1000 && !f.transport->independent_load().reserve;++i)std::this_thread::sleep_for(1ms);
    const auto learned=f.transport->independent_load().reserve;
    check(learned>=period && learned<=4*period,"actual deadline misses did not earn automatic reserve");
    for(unsigned i=0;i<3;++i) {
        f.write(chain,90+i);f.begin_virtual();
        auto receipt=std::make_shared<xrfg::InterfaceDeliveryReceipt>(i%2==0);
        f.transport->set_next_independent_deadline(ns()-4*period);
        xr_ok(f.submit(chain,float(i+10),XR_NULL_HANDLE,receipt),"auto fourth-refresh admission");
        xr_ok(f.transport->drain(),"auto fourth-refresh retirement");
    }
    for(int i=0;i<1000 && f.transport->independent_load().reserve<4*period;++i)std::this_thread::sleep_for(1ms);
    check(f.transport->independent_load().reserve==4*period,"production Auto cannot reach requested fourth refresh");
    const auto delivered_before=f.real_ends.load();
    for(unsigned i=0;i<4;++i) {
        f.write(chain,120+i);f.begin_virtual();
        auto receipt=std::make_shared<xrfg::InterfaceDeliveryReceipt>(i%2==0);
        f.transport->set_next_independent_deadline(ns()+period);
        xr_ok(f.submit(chain,float(i+20),XR_NULL_HANDLE,receipt),"auto recovered packet admission");
        xr_ok(f.transport->drain(),"auto recovered packet drain");
        check(receipt->outcome.load()==1,"auto failed a fresh recovered real/generated packet");
    }
    check(f.real_ends==delivered_before+4,"auto delivery fabricated fresh counts");
    check(f.pixels.size()>=4 && std::vector<unsigned>(f.pixels.end()-4,f.pixels.end())==std::vector<unsigned>({120,121,122,123}),"auto changed FIFO pixels");
    check(std::vector<float>(f.positions.end()-4,f.positions.end())==std::vector<float>({20,21,22,23}),"auto changed source poses");
    check(f.transport->independent_load().reserve>=learned,"auto shrank reserve before the stable hold elapsed");
    f.transport->stop();independent_fixture_mode=false;independent_fixture_auto=false;independent_fixture_buffer=0;period=saved_period;
    std::printf("AUTO_NATIVE %s: production default ignores legacy None,deadline losses raise bounded reserve,recovered real/generated FIFO pixels/poses PASS\n",d12?"D12":"D11");
}
void independent_deadline_test(bool d12) {
    const auto saved_period=period;period=50'000'000;
    independent_fixture_mode=true;independent_fixture_buffer=0;
    Fixture f(d12,true,[](unsigned){return int(period*3/4/1000);},false,true,false,8,false);
    auto chain=f.make_chain();f.unblock();
    auto send=[&](unsigned pixel,float pose,std::int64_t due) {
        f.write(chain,pixel);f.begin_virtual();
        auto receipt=std::make_shared<xrfg::InterfaceDeliveryReceipt>(false);
        f.transport->set_next_independent_deadline(due);
        xr_ok(f.submit(chain,pose,XR_NULL_HANDLE,receipt),"deadline content admission");
        xr_ok(f.transport->drain(),"deadline content drain");return receipt;
    };
    auto expired=send(40,1,ns()-5*period);
    check(expired->outcome.load()==-2 && f.real_ends==0,"None presented an expired packet or manufactured native success");
    check(f.real_acquires==0,"expired source was copied/acquired instead of culled by final preparation");
    check(f.transport->independent_load().reserve==0 && f.empty_ends==0,
        "None grew a reserve or submitted empty scene layers on a missed deadline");
    auto good=send(80,2,ns()+10*period);
    check(good->outcome.load()==1 && f.pixels==std::vector<unsigned>{80} && f.positions==std::vector<float>{2},
        "expiration did not release exact source/native owners for the next fresh image");
    independent_fixture_buffer=1;
    for(int i=0;i<4;++i)send(100+i,3+i,ns()-period);
    for(int i=0;i<1000 && !f.transport->independent_load().reserve;++i)std::this_thread::sleep_for(1ms);
    check(f.transport->independent_load().reserve==period,"Low did not learn a single bounded refresh allowance");
    const auto before_low=f.real_ends.load();
    auto allowed=send(160,8,ns()-period/10);
    check(allowed->outcome.load()==1 && f.real_ends>before_low,"Low failed to deliver an image within its one-refresh allowance");
    independent_fixture_buffer=0;
    auto none_again=send(180,9,ns()-5*period);
    check(none_again->outcome.load()==-2 && f.transport->independent_load().reserve==0,
        "live None kept learned allowance or delivered expired content");
    for(int i=0;i<500 && !f.replayed_ends;++i)std::this_thread::sleep_for(1ms);
    check(f.replayed_ends>0,"idle runtime scene did not receive safe heartbeat submissions");
    f.transport->stop();independent_fixture_mode=false;independent_fixture_buffer=0;period=saved_period;
    xrfg::InterfaceCycle cycle(1'000'000'000);cycle.producer_returned(1'010'000'000);
    auto synthetic=std::make_shared<xrfg::InterfaceDeliveryReceipt>(true);synthetic->discarded();
    auto real=std::make_shared<xrfg::InterfaceDeliveryReceipt>(false);real->completed(true,1'030'000'000,1'030'010'000,0,1'029'000'000);
    cycle.attach_native_delivery(synthetic);cycle.attach_native_delivery(real);
    float game{},generation{},delivery{};
    check(cycle.stages(1'010'000'000,1'030'010'000,30.01F,game,generation,delivery),
        "expired synthetic made delivered real stage metrics falsely N/A");
    std::printf("Independent %s: fixed deadline/None drop/Low learned <=1P/live cap0/exact ownership/legal cycle discard/metrics PASS\n",d12?"D12":"D11");
}
void independent_contract_test(bool d12) {
    independent_fixture_mode=true;
    Fixture f(d12,true,{},true,true,false,8,true);
    std::vector<XrSwapchain> handles;
    for(unsigned i=0;i<6;++i)handles.push_back(f.make_chain());
    f.begin_virtual();f.write(handles[0],30);xr_ok(f.submit(handles[0],1),"isolated first admission");
    f.wait_entered();
    auto admission=std::async(std::launch::async,[&]{
        for(unsigned i=1;i<handles.size();++i) {
            f.begin_virtual();f.write(handles[i],30+i*20);xr_ok(f.submit(handles[i],float(i+1)),"isolated queued admission");
        }
        xr_ok(f.transport->set_director_enabled(true),"old Director is bypassed");
        xr_ok(f.transport->set_buffer_capacity(2,true,true),"old Buffer is bypassed");
    });
    check(admission.wait_for(2s)==std::future_status::ready,"six source admissions independent of blocked native End");admission.get();
    check(f.real_ends==0,"blocked native End did not fabricate display progress");
    check(f.transport->buffer_capacity()==8,"old Buffer cannot shrink independent credits");
    f.unblock();f.wait_count(6);
    check(f.pixels==std::vector<unsigned>({30,50,70,90,110,130}),"independent FIFO exact pixels");
    check(f.positions==std::vector<float>({1,2,3,4,5,6}),"immutable source poses follow FIFO");
    for(std::size_t i=1;i<f.handoffs.size();++i) {
        if(f.handoffs[i]-f.handoffs[i-1]<period/2)
            std::fprintf(stderr,"Independent native gap D12=%u index=%zu actual=%.4fms expected=%.4fms\n",d12,i,
                (f.handoffs[i]-f.handoffs[i-1])/1e6,period/1e6);
        check(f.handoffs[i]-f.handoffs[i-1]>=period/2,"no adjacent catch-up burst");
    }
    f.transport->stop();independent_fixture_mode=false;
    std::puts(d12?"Independent D12 native-blocked admission/pixels/poses/cadence/stop PASS":"Independent D11 native-blocked admission/pixels/poses/cadence/stop PASS");
}
#include "independent_release_tail_test.inc"
#include "independent_queue_learning_test.inc"
#include "independent_early_release_test.inc"
void independent_d11_delivery_test(bool owned=false) {
    independent_fixture_mode=true;independent_fixture_d11_delivery=true;
    {
        Fixture f(false,true,{},false,true,false,8);f.throttled=false;
        if(owned)ok(xrfg::create_d3d12_device_for_d3d11(f.source_device11.Get(),&f.device12,&f.queue),"owned D12 source device");
        const auto chain=f.make_chain(false,3,owned?f.device12.Get():nullptr);f.write(chain,80);
        ComPtr<ID3D11Device5> producer,native;ComPtr<ID3D11DeviceContext4> source_context,native_context;
        ok(f.source_device11.As(&producer),"source device5");ok(f.device11.As(&native),"native device5");
        ok(f.source_context11.As(&source_context),"source context4");ok(f.context.As(&native_context),"native context4");
        ComPtr<ID3D11Fence> source_gate,native_gate;
        ok(producer->CreateFence(0,D3D11_FENCE_FLAG_SHARED,IID_PPV_ARGS(&source_gate)),"source queue gate");
        HANDLE shared{};ok(source_gate->CreateSharedHandle(nullptr,GENERIC_ALL,nullptr,&shared),"gate handle");
        const auto opened=native->OpenSharedFence(shared,IID_PPV_ARGS(&native_gate));CloseHandle(shared);ok(opened,"native gate view");
        std::promise<void> ready;auto completion=ready.get_future();
        f.preparation_callback=[&](std::uint64_t){ok(source_context->Wait(source_gate.Get(),1),"park future source work");source_context->Flush();};
        f.prepared_callback=[&](std::uint64_t){ready.set_value();};
        f.begin_virtual();xr_ok(f.submit(chain,1),"isolated delivery input");
        const bool independent=completion.wait_for(100ms)==std::future_status::ready;
        ok(native_context->Signal(native_gate.Get(),1),"release source queue");native_context->Flush();
        check(independent,"native D11 copy waited behind future game queue work");
        check(completion.wait_for(3s)==std::future_status::ready,"delivery cleanup copy completes");
        f.unblock();f.wait_count(1);xr_ok(f.transport->drain(),"isolated delivery drains");
        check(f.pixels==std::vector<unsigned>({80}) && f.positions==std::vector<float>({1}),"cross-device native D11 pixels/pose differ");
        f.transport->stop();f.preparation_callback={};f.prepared_callback={};
        // Stop retires the old packet. Its layer-array address may be reused
        // by a fresh allocation; it is not a replay identity across starts.
        f.previous_end_layers=nullptr;
        xr_ok(f.transport->start(),"isolated delivery restarts");f.write(chain,120);f.begin_virtual();xr_ok(f.submit(chain,2),"isolated delivery after restart");
        f.wait_count(2);xr_ok(f.transport->drain(),"isolated restart drain");
        check(f.pixels==std::vector<unsigned>({80,120}) && f.positions==std::vector<float>({1,2}),"isolated D11 restart pixels/pose differ");
        xr_ok(f.transport->destroy_swapchain(chain),"isolated delivery cleanup");
    }
    independent_fixture_d11_delivery=false;independent_fixture_mode=false;
    std::printf("D11_DELIVERY %s future game queue held; independent native copy; exact pixels/pose/restart PASS\n",owned?"owned":"ordinary");
}
XrSwapchain make_publication_lane(Fixture& f,unsigned lane) {
    XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};info.format=DXGI_FORMAT_R8G8B8A8_UNORM;
    info.width=info.height=info.arraySize=info.faceCount=info.mipCount=info.sampleCount=1;
    info.usageFlags=XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT|XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    XrSwapchain output{};
    xr_ok(f.transport->create_swapchain(&info,&output,D3D12_RESOURCE_STATE_RENDER_TARGET,1,
        reinterpret_cast<XrSwapchain>(500),nullptr,lane),"create private output publication lane");
    return output;
}
void independent_native_preparation_test(bool d12,bool cancel) {
    independent_fixture_mode=true;independent_fixture_buffer=0;
    Fixture f(d12);f.throttled=false;
    const std::array<XrSwapchain,3> output{make_publication_lane(f,1),make_publication_lane(f,0),make_publication_lane(f,1)};
    std::promise<void> third_prepared;auto ready=third_prepared.get_future();
    f.prepared_callback=[&](std::uint64_t seq){if(seq==3)third_prepared.set_value();};
    f.write(output[0],40);f.begin_virtual();xr_ok(f.submit(output[0],1),"first output");f.wait_entered();
    f.write(output[1],80);f.begin_virtual();xr_ok(f.submit(output[1],2),"next real output");
    f.write(output[2],120);f.begin_virtual();xr_ok(f.submit(output[2],3),"next generated output");
    const bool ahead=ready.wait_for(300ms)==std::future_status::ready;
    if(ahead) {
        const auto load=f.transport->independent_load();
        check(load.prepared==2 && load.delivered==0,"source observes two exact completed copies while native End remains blocked");
    }
    const bool protected_image=ahead && f.chains.size()==2 && f.native_releases==1 &&
        std::count_if(f.chains.begin(),f.chains.end(),[](auto& pair){return pair.second.owned && pair.second.waited;})==2;
    if(cancel) {
        auto stopped=std::async(std::launch::async,[&]{f.transport->stop();});
        const auto limit=std::chrono::steady_clock::now()+3s;
        for(;;){XrFrameState state{XR_TYPE_FRAME_STATE};if(f.transport->predict_frame(&state)==XR_ERROR_SESSION_NOT_RUNNING)break;
            check(std::chrono::steady_clock::now()<limit,"lookahead stop reaches cancellation");std::this_thread::yield();}
        f.unblock();check(stopped.wait_for(3s)==std::future_status::ready,"lookahead stop joins");stopped.get();
        check(f.native_releases==3 && std::none_of(f.chains.begin(),f.chains.end(),[](auto& pair){return pair.second.owned;}),"stop releases every acquired lane once");
        check(f.pixels==std::vector<unsigned>({40}),"cancellation preserves blocked native image");
        f.prepared_callback={};f.previous_end_layers=nullptr;
        xr_ok(f.transport->start(),"lookahead restart");f.write(output[0],160);f.begin_virtual();xr_ok(f.submit(output[0],4),"restarted output");
        f.wait_count(2);xr_ok(f.transport->drain(),"lookahead restart drain");
        check(f.pixels==std::vector<unsigned>({40,160}),"restart preserves pixels across native lanes");
    } else {
        f.unblock();f.wait_count(3);xr_ok(f.transport->drain(),"lookahead FIFO drain");
        check(f.pixels==std::vector<unsigned>({40,80,120}) && f.positions==std::vector<float>({1,2,3}),"lookahead exact FIFO pixels and poses");
        const auto load=f.transport->independent_load();
        check(!load.prepared && load.delivered==3 && load.ready_residence>=0,"source phase observations retire exact completed native outputs");
    }
    check(ahead,"real and following generated output must finish native copies before first End returns");
    check(protected_image,"future copies retain one waited image per native handle without replacing current release");
    for(auto handle:output)xr_ok(f.transport->destroy_swapchain(handle),"destroy drained publication lane");
    check(f.chains.empty(),"all publication lanes retire without native swapchain leaks");
    independent_fixture_mode=false;
    std::printf("INDEPENDENT_NATIVE_PREPARATION d12=%d cancel=%d two native lanes overlap copies with held End; pixels/poses/ownership/restart PASS\n",d12,cancel);
}
void publication_lane_budget_test(bool independent) {
    independent_fixture_mode=independent;
    Fixture f(true);f.native_chain_limit=1;f.unblock();
    const auto real=make_publication_lane(f,0),generated=make_publication_lane(f,1);
    check(f.chains.size()==1,"native limit or legacy mode preserves one shared source sink");
    for(auto [handle,color]:std::array<std::pair<XrSwapchain,unsigned>,2>{{{generated,40},{real,80}}}) {
        f.write(handle,color);f.begin_virtual();xr_ok(f.submit(handle,float(color)),"budget fallback output");
        f.wait_count(color/40);xr_ok(f.transport->drain(),"budget fallback drain");
    }
    check(f.pixels==std::vector<unsigned>({40,80}),"budget fallback retains distinct source pixels");
    xr_ok(f.transport->destroy_swapchain(real),"budget real cleanup");xr_ok(f.transport->destroy_swapchain(generated),"budget generated cleanup");
    check(f.chains.empty(),"budget fallback pool has no dangling native owner");
    independent_fixture_mode=false;
    std::printf("PUBLICATION_LANE_BUDGET independent=%d one native handle fallback and exact pixels PASS\n",independent);
}
void independent_copy_pipeline_test(bool cancel,bool diagnostics) {
    const auto saved_period=period;period=50'000'000;
    independent_fixture_mode=true;independent_fixture_buffer=4;
    Fixture f(true,true,{},false,diagnostics);f.throttled=false;
    const std::array<XrSwapchain,2> output{make_publication_lane(f,1),make_publication_lane(f,0)};
    f.write(output[0],40);f.write(output[1],80);
    std::promise<void> submitted_second;auto submitted=submitted_second.get_future();
    std::atomic_uint submitted_count{},completed_count{},waited_count{};
    std::promise<void> waited_second;auto waited=waited_second.get_future();
    f.image_wait_callback=[&](XrSwapchain,unsigned){if(++waited_count==2)waited_second.set_value();};
    f.diagnostic_work=[&](int stage,std::uint64_t seq,std::int64_t) {
        if(stage==13 && seq<=2 && ++submitted_count==2)submitted_second.set_value();
        if(stage==5)++completed_count;
    };
    // Block ONLY the native GPU copy queue. Both sources are already ready.
    // The old serial publisher cannot submit packet2 until this gate opens.
    ok(f.delivery_queue->Wait(f.gate.Get(),1),"hold native copy GPU completion");
    f.begin_virtual();xr_ok(f.submit(output[0],1),"first pending GPU copy");
    f.begin_virtual();xr_ok(f.submit(output[1],2),"second pending GPU copy");
    bool overlap=diagnostics?submitted.wait_for(150ms)==std::future_status::ready:false;
    if(!diagnostics) {
        // Native acquisition proves recording progressed without diagnostic
        // callbacks: one pending waited image on each distinct native owner.
        overlap=waited.wait_for(150ms)==std::future_status::ready;
    }
    check(!completed_count && !f.native_releases,"in-flight copies cannot release source/native ownership before their GPU fence");
    if(cancel) {
        auto stopped=std::async(std::launch::async,[&]{f.transport->stop();});
        check(stopped.wait_for(20ms)==std::future_status::timeout,"stop must drain the exact pending copy fences");
        check(!f.native_releases,"stop cannot release native images still written by the GPU");
        ok(f.gate->Signal(1),"complete held copies during stop");f.unblock();
        check(stopped.wait_for(3s)==std::future_status::ready,"copy completion worker joins after GPU drain");stopped.get();
        check(f.native_releases==2,"stop releases each waited native image once");
        f.previous_end_layers=nullptr;xr_ok(f.transport->start(),"restart copy pipeline");
        f.write(output[0],120);f.begin_virtual();xr_ok(f.submit(output[0],3),"post-stop copy pipeline output");
        f.wait_count(1);xr_ok(f.transport->drain(),"post-stop copy drain");
        check(f.pixels==std::vector<unsigned>({120}) && f.positions==std::vector<float>({3}),"restart retains exact new pixels and poses");
    } else {
        ok(f.gate->Signal(1),"complete two held copy banks");f.unblock();f.wait_count(2);
        xr_ok(f.transport->drain(),"two-bank FIFO drain");
        // Reuse each allocator repeatedly; shared destination ownership remains
        // valid only after the previous image has been released and delivered.
        for(unsigned n=2;n<6;++n) {
            f.write(output[n%2],40+40*n);f.begin_virtual();xr_ok(f.submit(output[n%2],float(n+1)),"reused completed copy bank");
            f.wait_count(n+1);xr_ok(f.transport->drain(),"reused copy bank drain");
        }
        check(f.pixels==std::vector<unsigned>({40,80,120,160,200,240}),"two-bank copies retain exact FIFO pixels through bank reuse");
        check(f.positions==std::vector<float>({1,2,3,4,5,6}),"two-bank copies preserve every frame pose");
        check(diagnostics?f.copy_clock_receipts==6:f.copy_clock_receipts==0,"each bank has independent GPU timestamps; logging off remains off");
    }
    check(overlap,"second native GPU copy must submit before first fence completes");
    for(auto h:output)xr_ok(f.transport->destroy_swapchain(h),"copy pipeline native ownership cleanup");
    check(f.chains.empty(),"copy pipeline leaves no native swapchain owners");
    independent_fixture_mode=false;period=saved_period;
    std::printf("INDEPENDENT_COPY_PIPELINE cancel=%d diagnostics=%d two submissions before GPU gate; exact ownership/FIFO/pixels/restart PASS\n",cancel,diagnostics);
}
void native_image_acquire_ordering_test(bool clean) {
    independent_fixture_mode=true;
    independent_fixture_binding_queue_handoff=true;
    independent_fixture_fg_copy_queue=!clean;
    Fixture f(true);
    f.throttled=false;
    f.transport->set_clean_bypass(clean);
    const auto chain=f.make_chain(false,1);
    f.write(chain,173);

    // Model a runtime that makes the native image writable by queuing work
    // on the graphics binding queue inside xrWaitSwapchainImage.
    f.image_wait_callback=[&](XrSwapchain,unsigned) {
        ok(f.delivery_queue->Wait(f.gate.Get(),1),"defer native image availability");
    };
    std::promise<void> submitted;
    auto queued=submitted.get_future();
    f.diagnostic_work=[&](int stage,std::uint64_t seq,std::int64_t) {
        if(stage==89 && seq==1)submitted.set_value();
    };
    f.begin_virtual();
    xr_ok(f.submit(chain,1),"submit frame with pending native image availability");
    check(queued.wait_for(2s)==std::future_status::ready,"copy submits without a CPU wait");

    // In both cases the writer is the non-binding queue. A marker behind
    // the copy must remain pending even if xrEndFrame is delayed separately.
    ComPtr<ID3D12Fence> marker;
    ok(f.device12->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&marker)),"writer marker");
    ok(f.queue->Signal(marker.Get(),1),"mark submitted copy");
    HANDLE done=CreateEventW(nullptr,FALSE,FALSE,nullptr);
    check(done!=nullptr,"writer event");
    ok(marker->SetEventOnCompletion(1,done),"watch writer marker");
    const auto before=WaitForSingleObject(done,50);
    ok(f.gate->Signal(1),"make native image writable");
    const auto after=before==WAIT_TIMEOUT?WaitForSingleObject(done,2000):before;
    CloseHandle(done);
    check(before==WAIT_TIMEOUT,clean?"producer copy overtook native image availability":
                                     "FG copy overtook native image availability");
    check(after==WAIT_OBJECT_0 && marker->GetCompletedValue()==1,"writer completes after acquire");
    f.unblock();
    f.wait_count(1);
    xr_ok(f.transport->drain(),"drain native image copy");
    check(f.pixels==std::vector<unsigned>{173} && f.native_releases==1,"native image copied and released once");
    xr_ok(f.transport->destroy_swapchain(chain),"destroy native acquire chain");
    independent_fixture_fg_copy_queue=false;
    independent_fixture_binding_queue_handoff=false;
    independent_fixture_mode=false;
}
void binding_queue_handoff_test(bool render) {
    independent_fixture_mode=true;
    independent_fixture_binding_queue_handoff=true;
    Fixture f(true);
    f.throttled=false;
    f.native_should_render=render;
    const auto chain=f.make_chain(false,1);
    f.write(chain,83);
    std::promise<void> feedback,second_copy;
    auto sample=feedback.get_future();
    auto queued_second=second_copy.get_future();
    f.diagnostic_work=[&](int stage,std::uint64_t seq,std::int64_t) {
        if(stage==63 && seq==1)feedback.set_value();
        if(stage==90 && seq==2)second_copy.set_value();
    };
    ok(f.delivery_queue->Wait(f.gate.Get(),1),"hold native D3D12 queue after source is ready");
    auto receipt=std::make_shared<xrfg::InterfaceDeliveryReceipt>(false);
    f.begin_virtual();
    xr_ok(f.submit(chain,1,XR_NULL_HANDLE,receipt),"submit source behind held native GPU queue");
    if(render) {
        f.wait_entered();
    } else {
        const auto limit=std::chrono::steady_clock::now()+2s;
        while((!receipt->outcome.load() || f.transport->independent_load().pending) &&
              std::chrono::steady_clock::now()<limit)std::this_thread::sleep_for(1ms);
        check(receipt->outcome==-1 && !f.transport->independent_load().pending,
              "empty native End retires its delivery credit while copy fence is pending");
    }
    check(f.native_releases==1 && !f.copy_clock_receipts,"real image released once before GPU gate opens");
    check(sample.wait_for(0ms)==std::future_status::timeout,"buffer has no GPU completion sample while the queue is blocked");
    unsigned index{};
    XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    check(f.transport->try_acquire_image(chain,&acquire,&index)==XR_TIMEOUT_EXPIRED,"private image still has an in-flight copy reader");
    check(f.transport->try_destroy_swapchain(chain)==XR_ERROR_CALL_ORDER_INVALID,"in-flight copy keeps the chain alive");
    auto drained=std::async(std::launch::async,[&]{return f.transport->drain();});
    check(drained.wait_for(20ms)==std::future_status::timeout,"drain waits for the outstanding copy");
    ok(f.gate->Signal(1),"allow GPU copy to finish");
    f.unblock();
    if(render)f.wait_count(1);
    check(drained.wait_for(3s)==std::future_status::ready,"drain wakes after both owners retire");
    xr_ok(drained.get(),"drain completed binding queue handoff");
    if(render) {
        check(receipt->outcome==1 && f.pixels==std::vector<unsigned>{83} && f.positions==std::vector<float>{1},
              "native runtime sees the exact submitted pixels and pose");
    }
    check(f.copy_clock_receipts==1,"GPU completion is reported once");
    check(sample.wait_for(2s)==std::future_status::ready,"buffer receives the measured completion of the delivered copy");
    f.write(chain,116);
    if(render) {
        ok(f.delivery_queue->Wait(f.gate.Get(),2),"hold second copy during shutdown");
        f.begin_virtual();
        xr_ok(f.submit(chain,2),"submit second source");
        check(queued_second.wait_for(2s)==std::future_status::ready,"second native copy was queued");
        auto stopped=std::async(std::launch::async,[&]{f.transport->stop();});
        check(stopped.wait_for(20ms)==std::future_status::timeout,"stop retains submitted copy resources");
        ok(f.gate->Signal(2),"complete second copy during shutdown");
        check(stopped.wait_for(3s)==std::future_status::ready,"stop drains worker and director");
        stopped.get();
        f.diagnostic_work={};
        f.previous_end_layers=nullptr;
        xr_ok(f.transport->start(),"restart queue-ordered handoff");
        f.write(chain,151);
        f.begin_virtual();
        xr_ok(f.submit(chain,3),"submit after restart");
        xr_ok(f.transport->drain(),"drain after restart");
        check(f.pixels.back()==151 && f.positions.back()==3 && f.native_releases==3,
              "restart presents the new image and each acquire is released once");
    }
    xr_ok(f.transport->destroy_swapchain(chain),"release and destroy after copy retirement");
    independent_fixture_binding_queue_handoff=false;
    independent_fixture_mode=false;
}

#include "private_native_image_state_tests.inc"
#include "private_optional_creation_tests.inc"
#include "private_background_creation_tests.inc"

void d11_binding_context_handoff_test(bool render) {
    independent_fixture_mode=true;
    independent_fixture_d11_delivery=true;
    independent_fixture_binding_queue_handoff=true;
    Fixture f(false,true,{},false,true,true,8,false,true);
    f.throttled=false;
    f.native_should_render=render;
    const auto chain=f.make_chain(false,1);
    f.write(chain,83);
    ComPtr<ID3D11Device5> native,producer;
    ComPtr<ID3D11DeviceContext4> native_context,source_context;
    ok(f.device11.As(&native),"native D3D11 device5");
    ok(f.source_device11.As(&producer),"producer D3D11 device5");
    ok(f.context.As(&native_context),"binding immediate context4");
    ok(f.source_context11.As(&source_context),"source immediate context4");
    ComPtr<ID3D11Fence> native_gate,producer_gate;
    ok(native->CreateFence(0,D3D11_FENCE_FLAG_SHARED,IID_PPV_ARGS(&native_gate)),"binding context GPU gate");
    HANDLE shared{};ok(native_gate->CreateSharedHandle(nullptr,GENERIC_ALL,nullptr,&shared),"share native GPU gate");
    const auto opened=producer->OpenSharedFence(shared,IID_PPV_ARGS(&producer_gate));
    CloseHandle(shared);ok(opened,"open native gate on the source device");
    ok(native_context->Wait(native_gate.Get(),1),"block only the delivery context");
    native_context->Flush();

    std::promise<void> measured;
    auto completion=measured.get_future();
    f.diagnostic_work=[&](int stage,std::uint64_t seq,std::int64_t) {
        if(stage==63 && seq==1)measured.set_value();
    };
    auto receipt=std::make_shared<xrfg::InterfaceDeliveryReceipt>(false);
    f.begin_virtual();
    f.transport->set_next_independent_deadline(0,false,{},xrfg::IndependentD3D11Copy::binding_context);
    xr_ok(f.submit(chain,1,XR_NULL_HANDLE,receipt),"source with a queued native D3D11 copy");
    if(render) {
        f.wait_entered();
    } else {
        const auto limit=std::chrono::steady_clock::now()+2s;
        while((!receipt->outcome.load() || f.transport->independent_load().pending) &&
              std::chrono::steady_clock::now()<limit)std::this_thread::sleep_for(1ms);
        check(receipt->outcome==-1 && !f.transport->independent_load().pending,
              "native End retires its empty slot while D3D11 copy is still queued");
    }
    check(!native_gate->GetCompletedValue() && f.native_releases==1,
          "binding context Release can follow submission before GPU completion");
    check(completion.wait_for(0ms)==std::future_status::timeout,"no readiness sample before the exact GPU fence");
    XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    unsigned index{};
    check(f.transport->try_acquire_image(chain,&acquire,&index)==XR_TIMEOUT_EXPIRED,
          "producer image remains retained until the cross-device copy completes");
    check(f.transport->try_destroy_swapchain(chain)==XR_ERROR_CALL_ORDER_INVALID,
          "pending D3D11 copy protects swapchain lifetime");
    auto drained=std::async(std::launch::async,[&]{return f.transport->drain();});
    check(drained.wait_for(20ms)==std::future_status::timeout,"drain waits for the D3D11 copy");
    ok(source_context->Signal(producer_gate.Get(),1),"release the binding context GPU gate");
    source_context->Flush();f.unblock();
    if(render)f.wait_count(1);
    check(drained.wait_for(3s)==std::future_status::ready,"copy completion retires the final D3D11 lease");
    xr_ok(drained.get(),"drain completed D3D11 binding copy");
    check(completion.wait_for(2s)==std::future_status::ready,"real fence completion trains the delivery reserve");
    if(render)
        check(receipt->outcome==1 && f.pixels==std::vector<unsigned>{83} && f.positions==std::vector<float>{1},
              "ordered reads on the binding device preserve native pixels and pose");
    xr_ok(f.transport->destroy_swapchain(chain),"destroy completed D3D11 swapchain");
    f.transport->stop();
    independent_fixture_binding_queue_handoff=false;
    independent_fixture_d11_delivery=false;
    independent_fixture_mode=false;
}

void d11_copy_interruption_test() {
    independent_fixture_mode=true;
    independent_fixture_d11_delivery=true;
    independent_fixture_binding_queue_handoff=true;
    independent_fixture_auto=true;
    Fixture f(false,true,{},false,true,true,8,false,true);
    f.throttled=false;
    f.prediction_horizon_ns=10*period;
    const auto first=f.make_chain(),second=f.make_chain();
    f.write(first,83);f.write(second,131);

    ComPtr<ID3D11Device5> device,producer;
    ComPtr<ID3D11DeviceContext4> context,producer_context;
    ComPtr<ID3D11Fence> gate,producer_gate;
    ok(f.device11.As(&device),"native device for the interruption");
    ok(f.context.As(&context),"native context for the interruption");
    ok(f.source_device11.As(&producer),"producer device for the interruption");
    ok(f.source_context11.As(&producer_context),"producer context for the interruption");
    ok(device->CreateFence(0,D3D11_FENCE_FLAG_SHARED,IID_PPV_ARGS(&gate)),"native interruption fence");
    HANDLE shared{};
    ok(gate->CreateSharedHandle(nullptr,GENERIC_ALL,nullptr,&shared),"share the interruption fence");
    const auto opened=producer->OpenSharedFence(shared,IID_PPV_ARGS(&producer_gate));
    CloseHandle(shared);ok(opened,"open the interruption fence on the producer");
    ok(context->Wait(gate.Get(),1),"hold queued native copies");
    context->Flush();

    std::atomic_uint interruptions{};
    f.diagnostic_work=[&](int stage,std::uint64_t sequence,std::int64_t) {
        if(stage==110 && sequence==1)++interruptions;
    };
    const auto due=ns()+2*period;
    const auto submit=[&](XrSwapchain chain,std::int64_t at,float pose) {
        f.begin_virtual();
        f.transport->set_next_independent_deadline(at,pose==1,{},xrfg::IndependentD3D11Copy::binding_context);
        xr_ok(f.submit(chain,pose),"queue an OFA output");
    };
    submit(first,due,1);
    f.wait_entered();
    submit(second,due+period,2);
    std::this_thread::sleep_for(45ms);
    check(ns()>due+period+period/2,"peer would expire at the steady deadline during the stall");
    ok(producer_context->Signal(producer_gate.Get(),1),"complete both interrupted copies");
    producer_context->Flush();
    f.unblock();
    f.wait_count(2);
    xr_ok(f.transport->drain(),"retire both interrupted outputs");
    f.transport->stop();
    check(interruptions==1,"one late native copy gap is one interruption");
    check(f.pixels==std::vector<unsigned>({83,131}) && f.positions==std::vector<float>({1,2}),
          "temporary allowance preserves already queued pixels and poses");
    check(f.transport->independent_load().reserve==0,"an interruption does not buy future admission credits");
    std::puts("Native D3D11 copy interruption: queued pair kept, future reserve unchanged");
    independent_fixture_auto=false;
    independent_fixture_binding_queue_handoff=false;
    independent_fixture_d11_delivery=false;
    independent_fixture_mode=false;
}

void d11_early_begin_test() {
    const auto saved_period=period;
    period=11'111'111;
    independent_fixture_mode=true;
    independent_fixture_d11_delivery=true;
    independent_fixture_binding_queue_handoff=true;
    independent_fixture_begin_work=3'250'000;
    Fixture f(false,true,{},false,true,true,8,false,true);
    f.throttled=false;
    f.prediction_horizon_ns=4*period;
    struct Sample {std::int64_t begin{},boundary{},entered{},wait{};};
    std::map<std::uint64_t,Sample> samples;
    std::atomic_uint acquired_behind_end{},binding_submissions{},ordered_copies{};
    f.diagnostic_work=[&](int stage,std::uint64_t seq,std::int64_t at) {
        if(stage==12 && seq>1)++acquired_behind_end;
        if(stage==90)++binding_submissions;
        if(stage==111)++ordered_copies;
        if(stage==108)samples[seq].begin=at;
        if(stage==109)samples[seq].boundary=at;
        if(stage==61)samples[seq].entered=at;
        if(stage==60)samples[seq].wait=at;
    };
    constexpr unsigned count=7;
    std::vector<unsigned> expected;
    for(unsigned i=0;i<count;++i) {
        const auto chain=f.make_chain();
        f.write(chain,48+17*i);
        f.begin_virtual();
        f.transport->set_next_independent_deadline(0,(i%2)==0,{},xrfg::IndependentD3D11Copy::binding_context);
        xr_ok(f.submit(chain,float(i+1)),"queue a ready OSR output on the native binding");
        expected.push_back(48+17*i);
    }
    f.wait_entered();
    const auto expires=std::chrono::steady_clock::now()+2s;
    while(!acquired_behind_end && std::chrono::steady_clock::now()<expires)
        std::this_thread::sleep_for(1ms);
    check(acquired_behind_end!=0,"next native image is acquired independently of the current End");
    std::this_thread::sleep_for(15ms);
    check(binding_submissions==1,
          "later native writes must not enter the first End's binding-context command stream");
    f.unblock();f.wait_count(count);
    xr_ok(f.transport->drain(),"drain the prepared OFA images");
    f.transport->stop();

    for(const auto& [sequence,sample]:samples) {
        check(sample.begin && sample.boundary && sample.entered && sample.wait,
              "each direct native packet has the full Begin/End timing witness");
        // Phase 1 (U2) / Phase 2 (U5): zero speculative early Begin ahead of End.
        check(sample.begin>=sample.boundary,"Begin must not open speculatively ahead of its delivery appointment");
        check(sample.entered>=sample.begin,"End immediately follows Begin");
    }
    check(samples.size()==count,"every direct native packet records Begin/End witnesses");
    check(binding_submissions==count && ordered_copies>=1,
          "waiting for the prior End releases every later binding copy");
    check(f.pixels==expected && f.positions==std::vector<float>({1,2,3,4,5,6,7}),
          "serial Begin preserves all native images and their metadata");
    for(std::size_t i=1;i<f.targets.size();++i) {
        check(f.targets[i]>f.targets[i-1],"serial Begin keeps distinct native predictions");
        check(f.handoffs[i]-f.handoffs[i-1]>=period/2,"serial Begin cannot bunch native End calls");
    }
    std::printf("D3D11 native serial Begin: %zu/%u non-speculative, exact native pixels and slots PASS\n",
        samples.size(),count);
    independent_fixture_begin_work=0;
    independent_fixture_binding_queue_handoff=false;
    independent_fixture_d11_delivery=false;
    independent_fixture_mode=false;
    period=saved_period;
}

void independent_expired_renewal_test(bool d12) {
    independent_fixture_mode=true;
    {
        Fixture f(d12,true,{},false,true,false,8,false);
        f.throttled=false;
        const auto chain=f.make_chain();
        f.unblock();
        f.begin_virtual();f.write(chain,40);xr_ok(f.submit(chain,1),"initial frame before expired-prediction stall");
        f.wait_count(1);
        xr_ok(f.transport->drain(),"initial frame drains");

        // Model VDXR/LibOVR after a hitch: xrWaitFrame returns immediately with
        // an expired prediction creeping +1ns per call until xrEndFrame runs.
        f.expired_clears_on_end=true;
        f.expired_until_end=true;
        const auto waits_before=f.real_waits.load();
        const auto discards_before=f.discarded_clocks.load();
        f.begin_virtual();f.write(chain,80);xr_ok(f.submit(chain,2),"frame queued while runtime returns expired predictions");
        f.wait_count(2);
        xr_ok(f.transport->drain(),"recovered frame drains");
        check(f.empty_ends.load()>=1,"bounded renewal must close stuck cycle with 0-layer EndFrame");
        check(f.discarded_clocks.load()-discards_before<40,"bounded renewal must not spin in XR_FRAME_DISCARDED loop");
        check(f.real_waits.load()-waits_before<40,"bounded renewal must not spin WaitFrame");
        check(f.pixels==std::vector<unsigned>({40,80}) && f.positions==std::vector<float>({1,2}),
            "queued frame delivers exact pixels and pose after expired-prediction recovery");

        // Permanently expired runtime: retries must stay paced (~1 refresh), never spinning.
        f.expired_clears_on_end=false;
        f.expired_until_end=true;
        const auto stall_waits=f.real_waits.load();
        const auto stall_empty=f.empty_ends.load();
        std::this_thread::sleep_for(80ms);
        const auto delta_waits=f.real_waits.load()-stall_waits;
        const auto delta_empty=f.empty_ends.load()-stall_empty;
        f.expired_until_end=false;
        f.transport->stop();
        check(delta_empty>=1,"permanently expired runtime closes cycles via recovery EndFrame");
        check(delta_waits<40,"permanently expired runtime must stay paced rather than spinning");
        std::printf("Independent %s expired-renewal recovery: empty_ends=%u stall_waits_80ms=%u PASS\n",
            d12?"D12":"D11",f.empty_ends.load(),delta_waits);
    }
    independent_fixture_mode=false;
}

void independent_vdxr_window_extend_test(bool d12) {
    const auto saved_period=period;
    period=13'888'888; // 72 Hz VDXR non-physical-clock runtime
    independent_fixture_mode=true;
    independent_fixture_buffer=0;
    {
        std::atomic_uint* discards_ptr{};
        std::atomic_uint last_discards{};
        auto variable_wait=[&](unsigned n) -> int {
            if(n==1)return 0;      // fast seed wait
            if(n==2)return 10'000; // 10 ms blocking wait (>= P/2 -> early use_grid=false end)
            if(n==3)return 0;      // fast prefetched wait (-> use_grid=true, granted past 1P cap)
            if(discards_ptr) {
                const auto d=discards_ptr->load();
                if(d>last_discards.exchange(d))return 10'000;
            }
            return 0;
        };
        Fixture f(d12,true,variable_wait,false,true,false,8,false);
        discards_ptr=&f.discarded_clocks;
        f.throttled=false;
        f.prediction_horizon_ns=5*period; // ~70 ms multi-refresh pose horizon (VDXR)
        f.advance_prediction_by_period=true;
        const auto chain=f.make_chain();
        f.unblock();

        // 1. Seed cadence and initial handoff.
        f.begin_virtual();f.write(chain,40);
        xr_ok(f.submit(chain,1),"seed VDXR Independent cadence");
        f.wait_count(1);
        xr_ok(f.transport->drain(),"seed frame drains");

        // 2. Submit frames 2..6 immediately while Wait #2 blocks 10 ms so Wait #2
        // delivers early (before cadence.target()) and Wait #3 sees granted past
        // window_start+P-1.25ms while predicted_qpc is still ~5P ahead.
        for(unsigned k=2;k<=6;++k) {
            f.begin_virtual();f.write(chain,20*(k+1));
            xr_ok(f.submit(chain,float(k)),"submit VDXR multi-refresh frame");
        }
        f.wait_count(6);
        xr_ok(f.transport->drain(),"all VDXR frames drain");
        const auto active_empty_ends=f.empty_ends.load();
        f.transport->stop();
        check(f.discarded_clocks.load()==0,
            "non-physical multi-refresh runtime must extend 1P window instead of discarding begun cycles");
        check(active_empty_ends==0,"non-physical window extend must not emit 0-layer frames");
        check(f.pixels==std::vector<unsigned>({40,60,80,100,120,140}) &&
            f.positions==std::vector<float>({1,2,3,4,5,6}),
            "VDXR non-physical window extend preserves exact pixels and monotonic poses");
        std::printf("Independent %s VDXR non-physical window extend: discarded=%u empty_ends=%u PASS\n",
            d12?"D12":"D11",f.discarded_clocks.load(),active_empty_ends);
    }
    independent_fixture_mode=false;
    period=saved_period;
}

void independent_duplicate_prediction_no_skip_test(bool d12) {
    const auto saved_period=period;
    period=11'111'111; // 90 Hz non-physical multi-refresh runtime (e.g. Pimax OpenXR)
    independent_fixture_mode=true;
    independent_fixture_buffer=0;
    {
        // Model Pimax OpenXR's blocking -> fast duplicate (+1ns) -> blocking
        // sequence: Wait #2 blocks ~9.5ms (early use_grid=false handoff), Wait #3
        // returns fast (1ms) with a monotonic-clamped duplicate prev+1ns
        // prediction while still ~3P ahead, and Wait #4+ block ~10ms again.
        // Without guarding v1287 on distinct_prediction and avoiding stale
        // fast_wait sleeps, Wait #3 extends the window and sleeps >11ms on the
        // duplicate timestamp, then Wait #4 sleeps another full period before
        // Begin despite having already blocked ~10ms.
        auto pimax_wait=[](unsigned n) -> int {
            if(n==1)return 10'500;
            if(n==2)return 9'500;  // early blocking wait (< 11.1ms)
            if(n==3)return 1'000;  // fast prefetched wait returning prev+1ns
            return 10'500;         // subsequent waits block normally
        };
        Fixture f(d12,true,pimax_wait,false,true,false,8,false);
        f.throttled=false;
        f.prediction_horizon_ns=3*period;
        f.advance_prediction_by_period=true;
        f.duplicate_prediction_wait=[](unsigned n){return n==3;};
        const auto chain=f.make_chain();
        f.unblock();

        for(unsigned k=1;k<=6;++k) {
            f.begin_virtual();f.write(chain,20*(k+1));
            xr_ok(f.submit(chain,float(k)),"submit Pimax duplicate-prediction test frame");
        }
        f.wait_count(6);
        xr_ok(f.transport->drain(),"all Pimax duplicate-prediction frames drain");
        const auto active_empty_ends=f.empty_ends.load();
        f.transport->stop();

        check(active_empty_ends==0,"duplicate +1ns recovery must not emit 0-layer frames");
        check(f.discarded_clocks.load()<=1,"duplicate +1ns recovery must stay bounded without discard loop");
        check(f.targets.size()==6,"all 6 fresh frames must be delivered");
        for(std::size_t i=1;i<f.targets.size();++i) {
            const auto dt=f.targets[i]-f.targets[i-1];
            check(dt>=period/2,"must not deliver a fresh frame on a duplicate +1ns predictedDisplayTime");
        }
        for(std::size_t i=1;i<f.handoffs.size();++i) {
            const auto wall_dt=f.handoffs[i]-f.handoffs[i-1];
            check(wall_dt<period*18/10,"stale fast_wait must not add a full-period pre-Begin sleep after a duplicate wait");
        }
        check(f.pixels==std::vector<unsigned>({40,60,80,100,120,140}) &&
            f.positions==std::vector<float>({1,2,3,4,5,6}),
            "duplicate-prediction recovery preserves exact pixels and monotonic poses");
        std::printf("Independent %s duplicate-prediction no-skip: discarded=%u ends=%zu PASS\n",
            d12?"D12":"D11",f.discarded_clocks.load(),f.targets.size());
    }
    independent_fixture_mode=false;
    period=saved_period;
}

void independent_steamvr_idle_recovery_test(bool d12) {
    const auto saved_period=period;
    period=11'111'111; // 90 Hz SteamVR physical clock
    independent_fixture_mode=true;
    independent_fixture_buffer=0;
    {
        // Model SteamVR 90 Hz: fast xrWaitFrame, ~7P prediction horizon, physical VSync
        // clock, and SteamVR's ~8P (89ms) xrBeginFrame penalty on XR_FRAME_DISCARDED.
        Fixture f(d12,true,{},true,true,false,8,false);
        f.throttled=false;
        f.prediction_horizon_ns=7*period;
        f.unblock();
        std::atomic_uint begin_stalls{};
        std::atomic_bool inject_one_begin_stall{};
        std::atomic_uint last_discards{};
        f.begin_callback=[&](unsigned) {
            const auto d=f.discarded_clocks.load();
            const bool discarded=d>last_discards.exchange(d);
            const bool injected=inject_one_begin_stall.exchange(false);
            if(discarded || injected) {
                ++begin_stalls;
                std::this_thread::sleep_for(std::chrono::nanoseconds(8*period));
            }
        };
        const auto chain=f.make_chain();

        // 1. Seed cadence and held frame.
        f.write(chain,40);f.begin_virtual();
        xr_ok(f.submit(chain,1),"seed SteamVR Independent cadence");
        f.wait_count(1);
        xr_ok(f.transport->drain(),"seed frame drains");
        for(int i=0;i<300 && !f.replayed_ends.load();++i)std::this_thread::sleep_for(1ms);
        check(f.replayed_ends.load()>0,"idle SteamVR session runs heartbeat replays");

        // 2. Sub-target arrival racing replay_cutoff while copy holds pending_target:
        // consumer must wait through the short copy instead of failing pin_held into
        // an un-ended cycle and triggering SteamVR's 89ms XR_FRAME_DISCARDED stall.
        const auto discards_before_race=f.discarded_clocks.load();
        const auto empty_before_race=f.empty_ends.load();
        f.preparation_callback=[](std::uint64_t){std::this_thread::sleep_for(3ms);};
        for(unsigned k=0;k<6;++k) {
            std::this_thread::sleep_for(28ms); // ~35 FPS sub-target at 90 Hz
            f.write(chain,60+k*10);f.begin_virtual();
            auto receipt=std::make_shared<xrfg::InterfaceDeliveryReceipt>(false);
            f.transport->set_next_independent_deadline(ns()+3*period);
            xr_ok(f.submit(chain,float(2+k),XR_NULL_HANDLE,receipt),"sub-target frame racing replay_cutoff");
            xr_ok(f.transport->drain(),"sub-target frame drains");
            check(receipt->outcome.load()==1,"sub-target frame must deliver without expiring");
        }
        f.preparation_callback={};
        check(f.discarded_clocks.load()==discards_before_race,
            "sub-target arrivals racing replay_cutoff must not abandon begun cycles (XR_FRAME_DISCARDED)");
        check(f.empty_ends.load()==empty_before_race,
            "sub-target arrivals must not emit 0-layer black frames");

        // 3. Post-expiry release_serial mismatch: force one prepared+released packet to
        // expire so held_serials no longer matches endpoint.release_serial, then wait
        // 30ms (~3 refreshes) before submitting a fresh frame. Consumer must hold the
        // begun cycle within SteamVR's prediction horizon rather than discarding it.
        const auto discards_before_exp=f.discarded_clocks.load();
        const auto empty_before_exp=f.empty_ends.load();
        const auto expired_before=f.transport->independent_load().expired;
        {
            f.write(chain,150);f.begin_virtual();
            auto exp_receipt=std::make_shared<xrfg::InterfaceDeliveryReceipt>(false);
            // Set deadline just far enough ahead to pass prepare()/publish() and
            // release_prepared(), then expire at consumer check.
            f.preparation_callback=[&](std::uint64_t){std::this_thread::sleep_for(12ms);};
            f.transport->set_next_independent_deadline(ns()+4'000'000);
            xr_ok(f.submit(chain,20,XR_NULL_HANDLE,exp_receipt),"late packet that expires after release");
            xr_ok(f.transport->drain(),"late packet drains");
            f.preparation_callback={};
        }
        std::this_thread::sleep_for(20ms); // sub-target gap (~2 refreshes) while held cannot be replayed
        f.write(chain,200);f.begin_virtual();
        auto fresh_receipt=std::make_shared<xrfg::InterfaceDeliveryReceipt>(false);
        f.transport->set_next_independent_deadline(ns()+3*period);
        xr_ok(f.submit(chain,21,XR_NULL_HANDLE,fresh_receipt),"fresh frame after post-expiry gap");
        xr_ok(f.transport->drain(),"fresh frame after post-expiry gap drains");
        check(fresh_receipt->outcome.load()==1,"fresh frame delivers cleanly after post-expiry gap");
        check(f.discarded_clocks.load()==discards_before_exp,
            "post-expiry gap within SteamVR horizon must not trigger XR_FRAME_DISCARDED stall");
        check(f.empty_ends.load()==empty_before_exp,
            "post-expiry gap within SteamVR horizon must not emit 0-layer black frames");
        const auto replays_after_recover=f.replayed_ends.load();
        for(int i=0;i<300 && f.replayed_ends.load()==replays_after_recover;++i)std::this_thread::sleep_for(1ms);
        check(f.replayed_ends.load()>replays_after_recover,
            "delivering a fresh frame restores heartbeat replays");

        // 4. Even a >horizon (~95ms) pause with no reusable held frame must close
        // cleanly at horizon expiry with zero XR_FRAME_DISCARDED stalls and deliver
        // the next fresh frame immediately when the game resumes.
        xr_ok(f.transport->destroy_swapchain(chain),"retire chain so held is unpinnable");
        const auto chain2=f.make_chain();
        const auto discards_before_long_pause=f.discarded_clocks.load();
        std::this_thread::sleep_for(95ms);
        check(f.discarded_clocks.load()==discards_before_long_pause,
            "beyond-horizon pause with unpinnable held must not trigger XR_FRAME_DISCARDED");
        f.write(chain2,210);f.begin_virtual();
        auto after_pause=std::make_shared<xrfg::InterfaceDeliveryReceipt>(false);
        f.transport->set_next_independent_deadline(ns()+3*period);
        xr_ok(f.submit(chain2,22,XR_NULL_HANDLE,after_pause),"frame after beyond-horizon pause");
        xr_ok(f.transport->drain(),"frame after beyond-horizon pause drains");
        check(after_pause->outcome.load()==1 && f.pixels.back()==210,
            "fresh frame delivers cleanly after beyond-horizon pause");

        // 5. If xrBeginFrame itself stalls >= 2P and expires a 90 Hz prediction while
        // held is unavailable, close the cycle immediately instead of cascading 3x 89ms.
        xr_ok(f.transport->destroy_swapchain(chain2),"retire chain2 so held is unpinnable");
        const auto chain3=f.make_chain();
        const auto stalls_before_inject=begin_stalls.load();
        const auto empty_before_inject=f.empty_ends.load();
        inject_one_begin_stall=true;
        for(int i=0;i<400 && f.empty_ends.load()==empty_before_inject;++i)std::this_thread::sleep_for(1ms);
        check(f.empty_ends.load()>=empty_before_inject+1,
            "stalled xrBeginFrame expiring prediction closes immediately via stage 56");
        check(begin_stalls.load()-stalls_before_inject<=1,
            "stalled xrBeginFrame must not cascade into repeated 89ms XR_FRAME_DISCARDED loops");
        std::this_thread::sleep_for(std::chrono::nanoseconds(2*period));
        f.write(chain3,220);f.begin_virtual();
        auto after_stall=std::make_shared<xrfg::InterfaceDeliveryReceipt>(false);
        f.transport->set_next_independent_deadline(ns()+4*period);
        xr_ok(f.submit(chain3,23,XR_NULL_HANDLE,after_stall),"recovery frame after forced Begin stall");
        xr_ok(f.transport->drain(),"recovery frame drains");
        check(after_stall->outcome.load()==1 && f.pixels.back()==220,
            "fresh frame delivers cleanly after stalled Begin recovery");
        f.begin_callback={};
        f.transport->stop();
        std::printf("Independent SteamVR %s idle/expiry recovery: discards=%u empty=%u expired=%llu PASS\n",
            d12?"D12":"D11",f.discarded_clocks.load(),f.empty_ends.load(),
            static_cast<unsigned long long>(f.transport->independent_load().expired-expired_before));
    }
    independent_fixture_mode=false;
    period=saved_period;
}

void independent_superseded_expiry_test(bool d12) {
    independent_fixture_mode=true;
    {
        Fixture f(d12,true,{},false,true,false,8,false);
        f.throttled=false;
        const auto chain=f.make_chain();
        f.unblock();

        // 1) Overloaded 4X batch far past the 4-refresh expiry ceiling with no
        // newer batch accepted: all 4 frames must deliver instead of starving
        // the headset at 0 FPS.
        const auto late_base=ns()-period*10;
        std::vector<std::shared_ptr<xrfg::InterfaceDeliveryReceipt>> overloaded;
        for(unsigned i=0;i<4;++i) {
            f.begin_virtual();f.write(chain,20+i);
            f.transport->set_next_independent_deadline(late_base+i*period,false,{i*period,true,true},
                xrfg::IndependentD3D11Copy::synchronous,1);
            auto receipt=std::make_shared<xrfg::InterfaceDeliveryReceipt>(i<3);
            xr_ok(f.submit(chain,float(i+1),XR_NULL_HANDLE,receipt),"overloaded 4X packet");
            overloaded.push_back(std::move(receipt));
        }
        xr_ok(f.transport->drain(),"overloaded 4X batch drains");
        for(const auto& r:overloaded)check(r->outcome.load()==1,"newest overloaded batch delivers instead of expiring");
        check(f.transport->independent_load().expired==0,"unsuperseded overloaded batch records zero expiries");

        // 2) An expired batch immediately superseded by a newer batch must still
        // expire so recovery sheds stale backlog without latency creep.
        const auto superseded_base=ns()-period*10;
        std::vector<std::shared_ptr<xrfg::InterfaceDeliveryReceipt>> stale_batch,fresh_batch;
        for(unsigned i=0;i<4;++i) {
            f.begin_virtual();f.write(chain,40+i);
            f.transport->set_next_independent_deadline(superseded_base+i*period,false,{i*period,true,true},
                xrfg::IndependentD3D11Copy::synchronous,2);
            auto receipt=std::make_shared<xrfg::InterfaceDeliveryReceipt>(i<3);
            xr_ok(f.submit(chain,float(10+i),XR_NULL_HANDLE,receipt),"superseded expired batch packet");
            stale_batch.push_back(std::move(receipt));
        }
        const auto fresh_base=ns()+period*4;
        for(unsigned i=0;i<2;++i) {
            f.begin_virtual();f.write(chain,60+i);
            f.transport->set_next_independent_deadline(fresh_base+i*period,false,{i*period,true,true},
                xrfg::IndependentD3D11Copy::synchronous,3);
            auto receipt=std::make_shared<xrfg::InterfaceDeliveryReceipt>(i==0);
            xr_ok(f.submit(chain,float(20+i),XR_NULL_HANDLE,receipt),"newer superseding batch packet");
            fresh_batch.push_back(std::move(receipt));
        }
        xr_ok(f.transport->drain(),"superseded and fresh batches drain");
        unsigned stale_dropped{};
        for(const auto& r:stale_batch)if(r->outcome.load()==-2)++stale_dropped;
        check(stale_dropped>=1 && f.transport->independent_load().expired>=1,
            "superseded expired batch is still discarded when a newer batch arrives");
        for(const auto& r:fresh_batch)check(r->outcome.load()==1,"newer superseding batch delivers");

        // 3) Resetting source_sequence back to 1 (FG off -> on) must not be
        // treated as superseded by the earlier higher source_sequence (3).
        f.begin_virtual();f.write(chain,70);
        f.transport->set_next_independent_deadline(0);
        auto passthrough=std::make_shared<xrfg::InterfaceDeliveryReceipt>(false);
        xr_ok(f.submit(chain,30.0F,XR_NULL_HANDLE,passthrough),"passthrough reset packet");
        xr_ok(f.transport->drain(),"passthrough drains");
        const auto expired_before_reset=f.transport->independent_load().expired;
        f.begin_virtual();f.write(chain,80);
        f.transport->set_next_independent_deadline(ns()-period*10,false,{0,true,true},
            xrfg::IndependentD3D11Copy::synchronous,1);
        auto post_reset=std::make_shared<xrfg::InterfaceDeliveryReceipt>(false);
        xr_ok(f.submit(chain,31.0F,XR_NULL_HANDLE,post_reset),"post-reset overloaded packet");
        xr_ok(f.transport->drain(),"post-reset packet drains");
        check(post_reset->outcome.load()==1 && f.transport->independent_load().expired==expired_before_reset,
            "reset source_sequence=1 is tracked monotonically and delivers");

        f.transport->stop();
        std::printf("Independent %s superseded-batch expiry: overloaded=4/4 stale_dropped=%u fresh=2/2 reset=1/1 PASS\n",
            d12?"D12":"D11",stale_dropped);
    }
    independent_fixture_mode=false;
}

void independent_d11_depth_swapchain_test() {
    independent_fixture_mode=true;independent_fixture_d11_delivery=true;
    {
        Fixture f(false,true,{},false,true,false,8);f.throttled=false;
        const auto color=f.make_chain();

        const auto make_depth=[&](DXGI_FORMAT format,XrSwapchainUsageFlags usage) {
            XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
            info.format=format;
            info.width=info.height=4;
            info.arraySize=info.faceCount=info.mipCount=info.sampleCount=1;
            info.usageFlags=usage;
            XrSwapchain handle{};
            xr_ok(f.transport->create_swapchain(&info,&handle,D3D12_RESOURCE_STATE_DEPTH_WRITE,3),
                "split D11 depth swapchain creation");
            std::array<XrSwapchainImageD3D11KHR,3> images;
            for(auto& img:images)img={XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR};
            unsigned count{};
            xr_ok(f.transport->enumerate_images(handle,3,&count,
                reinterpret_cast<XrSwapchainImageBaseHeader*>(images.data())),"enumerate split D11 depth");
            check(count==3 && images[0].texture!=nullptr,"split D11 depth images created");
            ComPtr<ID3D11Device> owner;
            images[0].texture->GetDevice(&owner);
            check(owner.Get()==f.source_device11.Get(),"depth texture lives on game D11 device");
            return handle;
        };

        const auto depth_d24=make_depth(DXGI_FORMAT_D24_UNORM_S8_UINT,
            XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
        const auto depth_typeless=make_depth(DXGI_FORMAT_R32G8X24_TYPELESS,
            XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT|XR_SWAPCHAIN_USAGE_SAMPLED_BIT);

        // Acquire/wait/release the depth swapchain just as a DX11 app/UEVR does.
        unsigned depth_index{};
        XrSwapchainImageAcquireInfo acq{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        XrSwapchainImageWaitInfo wt{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};wt.timeout=XR_INFINITE_DURATION;
        XrSwapchainImageReleaseInfo rel{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xr_ok(f.transport->acquire_image(depth_typeless,&acq,&depth_index),"acquire D11 depth");
        xr_ok(f.transport->wait_image(depth_typeless,&wt),"wait D11 depth");
        xr_ok(f.transport->release_image(depth_typeless,&rel),"release D11 depth");

        bool saw_stripped_depth=false;
        f.inspect_layers=[&](const XrFrameEndInfo* info) {
            if(!info || !info->layerCount)return;
            auto* proj=reinterpret_cast<const XrCompositionLayerProjection*>(info->layers[0]);
            if(proj->type==XR_TYPE_COMPOSITION_LAYER_PROJECTION && proj->viewCount==1) {
                check(proj->views[0].next==nullptr,"unshared D11 depth hint omitted on split delivery");
                saw_stripped_depth=true;
            }
        };

        f.unblock();
        f.write(color,144);
        f.begin_virtual();
        XrCompositionLayerDepthInfoKHR depth_info{XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR};
        depth_info.subImage={depth_typeless,{{0,0},{4,4}},0};
        depth_info.minDepth=0.0f;depth_info.maxDepth=1.0f;depth_info.nearZ=0.1f;depth_info.farZ=100.0f;
        XrCompositionLayerProjectionView view{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        view.next=&depth_info;
        view.subImage={color,{{0,0},{1,1}},0};
        view.pose.orientation.w=1.0f;
        view.pose.position.x=3.0f;
        XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        proj.space=reinterpret_cast<XrSpace>(9);
        proj.viewCount=1;proj.views=&view;
        const XrCompositionLayerBaseHeader* layer=reinterpret_cast<const XrCompositionLayerBaseHeader*>(&proj);
        XrFrameEndInfo end_info{XR_TYPE_FRAME_END_INFO};
        end_info.displayTime=1;
        end_info.environmentBlendMode=XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        end_info.layerCount=1;end_info.layers=&layer;
        xr_ok(f.transport->end_frame(&end_info),"submit color + unshared D11 depth");
        f.wait_count(1);
        xr_ok(f.transport->drain(),"split D11 depth frame drains");
        check(saw_stripped_depth,"native end saw stripped unshared D11 depth");
        check(f.pixels==std::vector<unsigned>({144}) && f.positions==std::vector<float>({3.0f}),
            "split D11 color pixels/pose delivered cleanly alongside depth swapchain");
        xr_ok(f.transport->destroy_swapchain(depth_typeless),"destroy typeless depth");
        xr_ok(f.transport->destroy_swapchain(depth_d24),"destroy D24S8 depth");
        xr_ok(f.transport->destroy_swapchain(color),"destroy color");
    }
    independent_fixture_d11_delivery=false;independent_fixture_mode=false;
    std::puts("Independent split D3D11 depth swapchain creation and delivery PASS");
}

void independent_steamlink_serial_pacing_test() {
    independent_fixture_mode=true;
    {
        Fixture f(true,true,[](unsigned n){return n>1?9000:0;},true);
        f.throttled=false;
        f.physical_clock_streaming=true;
        std::atomic_bool saw_streaming_latch{false};
        std::atomic_bool saw_physical_slew{false};
        f.diagnostic_work=[&](int stage,std::uint64_t seq,std::int64_t) {
            if(stage==107 && seq==2)saw_streaming_latch=true;
            if(stage==107 && seq==0)saw_physical_slew=true;
        };
        const auto color=f.make_chain();
        f.unblock();
        std::vector<unsigned> expected;
        for(unsigned i=1;i<=6;++i) {
            const unsigned v=40+i*10;
            expected.push_back(v);
            f.write(color,v);
            f.begin_virtual();
            xr_ok(f.submit(color,float(i)),"submit streaming serial frame");
        }
        f.wait_count(6);
        xr_ok(f.transport->drain(),"steamlink serial pacing drains");
        check(saw_streaming_latch.load(),"streaming physical clock latched via trace(107,2)");
        check(!saw_physical_slew.load(),"streaming physical clock skips vsync-3ms slew");
        check(f.overlapped_wait_count.load()==0,"streaming physical clock runs xrWaitFrame strictly after xrEndFrame");
        check(f.pixels==expected,"all streaming serial frames delivered cleanly in order");
        xr_ok(f.transport->destroy_swapchain(color),"destroy color");
    }
    independent_fixture_mode=false;
    std::puts("Independent Steam Link serial pacing PASS");
}

void independent_serial_pacing_test(bool d12) {
    const auto saved_period=period;
    period=11'111'111; // 90 Hz
    independent_fixture_mode=true;
    for(bool has_physical_clock:{false,true}) {
        Fixture f(d12,true,[](unsigned n){return n>1?8'500:0;},has_physical_clock);
        f.throttled=false;
        std::atomic_bool saw_open_loop_slew{false};
        f.diagnostic_work=[&](int stage,std::uint64_t seq,std::int64_t) {
            if(stage==107 && (seq==0 || seq==1))saw_open_loop_slew=true;
        };
        const auto color=f.make_chain();
        f.unblock();
        std::vector<unsigned> expected;
        for(unsigned i=1;i<=5;++i) {
            const unsigned v=40+i*10;
            expected.push_back(v);
            f.write(color,v);
            f.begin_virtual();
            xr_ok(f.submit(color,float(i)),"submit serial pacing frame");
        }
        f.wait_count(5);
        xr_ok(f.transport->drain(),"serial pacing drains");
        // Verify immediate held replay when serial xrWaitFrame wakes with no new producer frame.
        const auto replays_before=f.replayed_ends.load();
        std::this_thread::sleep_for(45ms);
        const auto replays_after=f.replayed_ends.load();
        f.transport->stop();
        check(f.wait_thread && f.wait_thread==f.delivery_thread,"U1: xrWaitFrame must run on the exact same thread as xrBeginFrame/xrEndFrame");
        check(f.overlapped_wait_count.load()==0,"U1: zero overlapped xrWaitFrame calls across all runtimes");
        check(f.discarded_clocks.load()==0,"U2: zero XR_FRAME_DISCARDED cycles");
        check(replays_after>=replays_before+2,"U2: serial blocking wake immediately replays held frame without sleeping out the window");
        check(!saw_open_loop_slew.load() && f.transport->consume_wait_boundary_slew_ns()==0,
            "U4: serial blocking xrWaitFrame bypasses open-loop phase chasing");
        check(f.pixels==expected,"serial pacing preserves exact ordered pixels");
        xr_ok(f.transport->destroy_swapchain(color),"destroy serial pacing chain");
        std::printf("Independent %s serial pacing (phys=%d): same_thread=1 overlap=0 discards=0 replays=%u PASS\n",
            d12?"D12":"D11",has_physical_clock?1:0,replays_after-replays_before);
    }
    independent_fixture_mode=false;
    period=saved_period;
}

void independent_phase2_gpu_handoff_test() {
    // 1. v1350: D3D12 clean_bypass on producer_queue12 MUST await copy12 GPU
    // completion before enqueueing for real.end() so runtimes never receive
    // unfinished frames (which stalled SteamVR PostPresentHandoff, StrandXR's
    // N-2 fence, and VDXR's priority-15 GetData() spin), while keeping source
    // read-leases protected until copy12 completes.
    {
        independent_fixture_mode=true;
        independent_fixture_binding_queue_handoff=true;
        Fixture f(true,true,{},false,true,false,8,false);
        f.throttled=false;
        f.transport->set_clean_bypass(true);
        const auto chain=f.make_chain(false,1);
        f.write(chain,173);
        // Gate producer_queue12 AFTER write so the clean_bypass copy on
        // producer_queue12 cannot complete on the GPU until f.gate signals.
        ok(f.queue->Wait(f.gate.Get(),1),"hold producer_queue12 behind GPU gate");
        f.begin_virtual();
        xr_ok(f.submit(chain,1),"submit clean_bypass frame with gated producer queue");
        // Consumer must NOT reach real.end() while producer_queue12 copy is still gated.
        {
            std::unique_lock lock(f.mutex);
            check(!f.changed.wait_for(lock,35ms,[&]{return f.end_entered.load();}),
                "v1350: clean_bypass producer copy must await GPU completion before calling real.end()");
        }
        // Source private image must remain read-leased while GPU copy is still gated.
        auto writer=std::async(std::launch::async,[&]{f.write(chain,211);});
        check(writer.wait_for(35ms)==std::future_status::timeout,
            "v1350: source read-lease must stay protected while producer copy is still in flight");
        // Release GPU gate: copy12 completes, packet enqueues, real.end() runs with exact pixel 173.
        ok(f.gate->Signal(1),"release producer_queue12 GPU gate");
        f.wait_entered();
        f.unblock();
        f.wait_count(1);
        check(writer.wait_for(2s)==std::future_status::ready,"v1350: source read-lease releases once copy12 completes");
        writer.get();
        xr_ok(f.transport->drain(),"v1350 clean_bypass drain");
        check(f.pixels==std::vector<unsigned>({173}),"v1350: GPU-completed clean_bypass read exact pixels");
        f.transport->stop();
        xr_ok(f.transport->destroy_swapchain(chain),"v1350 clean_bypass destroy");
        independent_fixture_binding_queue_handoff=false;
        independent_fixture_mode=false;
        std::puts("Phase 2 v1350: clean_bypass awaits copy12 before xrEndFrame (safe source lease, zero runtime stall) PASS");
    }
    // 2. U5: D3D11 pipelined binding-context handoff works on non-SteamVR runtimes
    // (VDXR/Oculus/Pimax) without requiring steamvr_runtime.
    {
        independent_fixture_mode=true;
        independent_fixture_d11_delivery=true;
        independent_fixture_binding_queue_handoff=true;
        Fixture f(false,true,{},false,true,false,8,false,true);
        f.throttled=false;
        const auto chain=f.make_chain();
        f.unblock();
        for(unsigned i=1;i<=4;++i) {
            f.write(chain,40+i*25);
            f.begin_virtual();
            f.transport->set_next_independent_deadline(0,(i%2)==1,{},xrfg::IndependentD3D11Copy::binding_context);
            xr_ok(f.submit(chain,float(i)),"U5 non-SteamVR D3D11 pipelined frame");
        }
        f.wait_count(4);
        xr_ok(f.transport->drain(),"U5 non-SteamVR D3D11 drain");
        check(f.pixels==std::vector<unsigned>({65,90,115,140}),"U5 non-SteamVR D3D11 pipelining exact pixels");
        f.transport->stop();
        xr_ok(f.transport->destroy_swapchain(chain),"U5 non-SteamVR D3D11 destroy");
        independent_fixture_binding_queue_handoff=false;
        independent_fixture_d11_delivery=false;
        independent_fixture_mode=false;
        std::puts("Phase 2 U5: non-SteamVR D3D11 pipelined delivery PASS");
    }
}

void independent_phase3_runtime_polish_test() {
    const auto saved_period=period;
    period=11'111'111; // 90 Hz
    // 1. VDXR fast-wait spin-suppression hold vs immediate submit on blocking wait,
    //    advancing anchor by +P across consecutive fast waits with zero cumulative drift.
    {
        independent_fixture_mode=true;
        independent_fixture_vdxr=true;
        // Wait #1=0ms (seed), #2=3ms (moderate blocking VDXR wake >=1ms, <P/2 -> seeds anchor + immediate submit),
        // #3..#6=0ms (consecutive fast VDXR waits -> steady 1P cadence, no -3.5ms drift).
        auto vdxr_wait=[](unsigned n) -> int {
            if(n==2)return 3'000;
            return 0;
        };
        Fixture f(true,true,vdxr_wait,false,true,false,8,false);
        f.throttled=false;
        f.prediction_horizon_ns=4*period;
        f.advance_prediction_by_period=true;
        const auto chain=f.make_chain();
        f.unblock();
        for(unsigned k=1;k<=6;++k) {
            f.write(chain,40+k*20);f.begin_virtual();
            xr_ok(f.submit(chain,float(k)),"VDXR polish frame");
        }
        f.wait_count(6);
        xr_ok(f.transport->drain(),"VDXR polish drain");
        f.transport->stop();
        check(f.native_wait_to_end.size()==6 && f.handoffs.size()==6,"VDXR delivered all 6 frames");
        check(f.native_wait_to_end[1]<3'000'000,"VDXR blocking wait (>=P/2) submits xrEndFrame immediately");
        for(std::size_t k=2;k<6;++k) {
            check(f.native_wait_to_end[k]>=5'000'000,"VDXR fast wait (<1ms) holds xrEndFrame to suppress LibOVR spin loop");
        }
        for(std::size_t k=3;k<6;++k) {
            const auto dt=f.handoffs[k]-f.handoffs[k-1];
            check(dt>=9'000'000 && dt<=14'000'000,"VDXR consecutive fast waits must hold steady ~1P cadence without cumulative -3.5ms drift");
        }
        check(f.pixels==std::vector<unsigned>({60,80,100,120,140,160}),"VDXR polish exact pixels");
        xr_ok(f.transport->destroy_swapchain(chain),"VDXR polish destroy");
        independent_fixture_vdxr=false;
        independent_fixture_mode=false;
        std::printf("Phase 3 VDXR fast-wait hold: blocking_lead=%.2fms fast_hold=%.2fms dt3=%.2fms dt4=%.2fms PASS\n",
            f.native_wait_to_end[1]/1e6,f.native_wait_to_end[2]/1e6,
            (f.handoffs[3]-f.handoffs[2])/1e6,(f.handoffs[4]-f.handoffs[3])/1e6);
    }
    // 2. StrandXR sub-cap clean_bypass demand pacing: when all-off passthrough
    //    is sub-cap, wait on demand instead of spamming full-rate replays that
    //    double compositor/encoder GPU load, while delivering fresh frames immediately.
    {
        independent_fixture_mode=true;
        independent_fixture_strandxr=true;
        Fixture f(true,true,[](unsigned n){return n>1?9'000:0;},false,true,false,8,false);
        f.throttled=false;
        f.transport->set_clean_bypass(true);
        const auto chain=f.make_chain();
        f.unblock();
        f.write(chain,77);f.begin_virtual();
        xr_ok(f.submit(chain,1),"StrandXR clean_bypass frame 1");
        f.wait_count(1);
        xr_ok(f.transport->drain(),"StrandXR clean_bypass frame 1 drain");
        // Allow one sub-cap idle observation to arm clean_subcap_active, then measure 65ms idle.
        std::this_thread::sleep_for(25ms);
        const auto replays_before=f.replayed_ends.load();
        std::this_thread::sleep_for(65ms);
        const auto replays_after=f.replayed_ends.load();
        check(replays_after<=replays_before+1,
            "StrandXR sub-cap clean_bypass must use demand pacing instead of spamming full-rate replays");
        f.write(chain,188);f.begin_virtual();
        xr_ok(f.submit(chain,2),"StrandXR clean_bypass fresh frame after idle");
        f.wait_count(2);
        xr_ok(f.transport->drain(),"StrandXR clean_bypass fresh frame drain");
        f.transport->stop();
        check(f.pixels==std::vector<unsigned>({77,188}),"StrandXR clean_bypass exact pixels after demand wait");
        xr_ok(f.transport->destroy_swapchain(chain),"StrandXR clean_bypass destroy");
        independent_fixture_strandxr=false;
        independent_fixture_mode=false;
        std::printf("Phase 3 StrandXR sub-cap demand pacing: replays_in_65ms=%u PASS\n",
            replays_after-replays_before);
    }
    // 3. U6 Half-Rate Detection (both period-doubling and Meta ASW displayTime-doubling).
    for(bool meta_asw_mode:{false,true}) {
        independent_fixture_mode=true;
        Fixture f(true,true,[](unsigned n){return n>1?5'000:0;},false,true,false,8,false);
        f.throttled=false;
        f.prediction_horizon_ns=3*period;
        f.advance_prediction_by_period=true;
        std::atomic_bool inject_half_rate{false};
        if(!meta_asw_mode) {
            f.period_override_fn=[&](unsigned) -> std::int64_t {
                return inject_half_rate.load()?period*2:period;
            };
        }
        std::atomic_uint half_rate_enter{},half_rate_exit{};
        f.diagnostic_work=[&](int stage,std::uint64_t seq,std::int64_t) {
            if(stage==113) {if(seq==1)++half_rate_enter; else ++half_rate_exit;}
        };
        const auto chain=f.make_chain();
        f.unblock();
        for(unsigned k=1;k<=3;++k) {
            f.write(chain,20*k);f.begin_virtual();
            xr_ok(f.submit(chain,float(k)),"U6 baseline frame");
        }
        f.wait_count(3);
        check(!f.transport->independent_load().runtime_half_rate,"U6 baseline must not report half-rate");
        if(meta_asw_mode)f.display_step_override_ns=period*2;
        else inject_half_rate=true;
        for(unsigned k=4;k<=8;++k) {
            f.write(chain,20*k);f.begin_virtual();
            xr_ok(f.submit(chain,float(k)),"U6 half-rate frame");
        }
        f.wait_count(8);
        const auto load_hr=f.transport->independent_load();
        check(load_hr.runtime_half_rate && half_rate_enter.load()>=1,
            "U6 must detect runtime half-rate throttling and emit trace(113,1)");
        check(load_hr.period==period,"U6 must protect OFXR native period estimate from half-rate inflation");
        if(meta_asw_mode)f.display_step_override_ns=0;
        else inject_half_rate=false;
        for(unsigned k=9;k<=13;++k) {
            f.write(chain,100+k);f.begin_virtual();
            xr_ok(f.submit(chain,float(k)),"U6 recovery frame");
        }
        f.wait_count(13);
        xr_ok(f.transport->drain(),"U6 recovery drain");
        check(!f.transport->independent_load().runtime_half_rate && half_rate_exit.load()>=1,
            "U6 must clear runtime_half_rate and emit trace(113,0) on full-rate recovery");
        f.transport->stop();
        xr_ok(f.transport->destroy_swapchain(chain),"U6 destroy");
        independent_fixture_mode=false;
        std::printf("Phase 3 U6 half-rate guard (%s): enter=%u exit=%u period_protected=%lld PASS\n",
            meta_asw_mode?"Meta ASW delta-2P":"period-2P",half_rate_enter.load(),half_rate_exit.load(),
            static_cast<long long>(load_hr.period));
    }
    period=saved_period;
}

void independent_fast_wait_no_latch_test() {
    // Reproduces pid34604 TID 39876 on SteamVR D3D11: a real VSync-blocking
    // runtime where one slow frame (> 3/4 P between prev_wait_leave and
    // wait_enter) causes the next xrWaitFrame to return in ~0.3 ms. Without
    // filtering out inter-wait work >= 3/4 P and requiring >= 2 genuinely
    // non-blocking waits, nonblocking_wait sleeps 10+ ms before xrEndFrame and
    // permanently self-latches SteamVR into 0.02 ms waits + open-loop sleeps.
    const auto saved_period=period;
    period=11'111'111; // 90 Hz
    independent_fixture_mode=true;
    independent_fixture_steamvr=true;
    {
        // Model a real VSync pacemaker: WaitGetPoses returns at next tick on
        // the 11.11 ms grid (0 ms if the previous cycle already took >= 11.11 ms,
        // otherwise blocks for the remainder of the period).
        std::atomic<std::int64_t> next_vsync_ns{0};
        auto vsync_wait=[&](unsigned n) -> int {
            const auto now=ns();
            if(n==1) {
                next_vsync_ns.store(now+period);
                return 0;
            }
            auto target=next_vsync_ns.load();
            if(now>=target) {
                // Previous cycle consumed >= 1P -> WaitGetPoses is already ready!
                while(target<=now)target+=period;
                next_vsync_ns.store(target);
                return 0;
            }
            const auto rem_us=static_cast<int>((target-now)/1000);
            next_vsync_ns.store(target+period);
            return rem_us;
        };
        Fixture f(false,true,vsync_wait,true,true,false,8,false,true);
        f.throttled=false;
        f.prediction_horizon_ns=3*period;
        f.advance_prediction_by_period=true;
        // Inject one 10.6 ms slow EndFrame on frame #3 (index 2) so Wait #4
        // returns in < 0.5 ms. Frames 4..8 must NOT self-latch into 10 ms holds!
        f.end_work_us=[](unsigned delivered) -> int {
            return delivered==2?10'600:100;
        };
        const auto chain=f.make_chain();
        f.unblock();
        for(unsigned k=1;k<=8;++k) {
            f.write(chain,20+k*20);f.begin_virtual();
            xr_ok(f.submit(chain,float(k)),"fast-wait no-latch frame");
        }
        f.wait_count(8);
        xr_ok(f.transport->drain(),"fast-wait no-latch drain");
        f.transport->stop();
        check(f.native_wait_to_end.size()==8,"all 8 frames delivered");
        // Frames 4..8 (indices 3..7) must stay in immediate serial blocking mode
        // with Wait->End < 3 ms (never latching into ~10.5 ms open-loop sleeps).
        for(std::size_t i=3;i<8;++i) {
            check(f.native_wait_to_end[i]<3'000'000,
                "single slow frame must not self-latch SteamVR into open-loop cadence sleeps");
        }
        xr_ok(f.transport->destroy_swapchain(chain),"fast-wait no-latch destroy");
        std::printf("Fast-wait no-latch (pid34604 repro): post-hitch Wait->End max=%.3fms PASS\n",
            (*std::max_element(f.native_wait_to_end.begin()+3,f.native_wait_to_end.end()))/1e6);
    }
    independent_fixture_steamvr=false;
    independent_fixture_mode=false;
    period=saved_period;
}

void independent_steamframe_end_paced_test() {
    // 1. Steam Frame / streaming SteamVR phase inversion:
    //    xrWaitFrame returns in <1 ms while xrEndFrame blocks >= P/2.
    //    After 3 consecutive blocking-EndFrame fast waits, steamvr_end_paced_grid
    //    latches, slews to the physical VSync anchor, and keeps short-EndFrame
    //    bursts spaced >= 3/4 P apart. Once xrWaitFrame resumes blocking, it
    //    disengages cleanly with no further open-loop slews.
    {
        const auto saved_period=period;
        period=13'888'889; // 72 Hz
        independent_fixture_mode=true;
        independent_fixture_steamvr=true;
        std::atomic<unsigned> physical_slews{0};
        std::atomic<unsigned> slews_after_recovery{0};
        std::atomic_bool wait_blocking_resumed{false};
        auto steamframe_wait=[&](unsigned n) -> int {
            if(n<=8)return 0;
            wait_blocking_resumed.store(true,std::memory_order_release);
            return 10'000;
        };
        Fixture f(true,true,steamframe_wait,true,true,false,8,false,true);
        f.throttled=false;
        f.physical_clock_streaming=true;
        f.prediction_horizon_ns=4*period;
        f.advance_prediction_by_period=true;
        f.end_work_us=[](unsigned delivered) -> int {
            if(delivered<=3)return 10'000;
            if(delivered<=7)return 3'500;
            return 200;
        };
        f.diagnostic_work=[&](int stage,std::uint64_t seq,std::int64_t) {
            if(stage==107 && seq==0) {
                ++physical_slews;
                if(wait_blocking_resumed.load(std::memory_order_acquire))
                    ++slews_after_recovery;
            }
        };
        const auto chain=f.make_chain();
        f.unblock();
        std::vector<unsigned> expected;
        for(unsigned k=1;k<=11;++k) {
            const unsigned v=20+k*15;
            expected.push_back(v);
            f.write(chain,v);
            f.begin_virtual();
            xr_ok(f.submit(chain,float(k)),"steamframe end-paced frame");
        }
        f.wait_count(11);
        xr_ok(f.transport->drain(),"steamframe end-paced drain");
        f.transport->stop();
        check(f.overlapped_wait_count.load()==0,"steamframe end-paced has zero overlapped waits");
        check(f.discarded_clocks.load()==0,"steamframe end-paced emits zero XR_FRAME_DISCARDED cycles");
        check(f.pixels==expected,"steamframe end-paced preserves exact FIFO pixel order");
        check(physical_slews.load()>=1,"steamframe end-paced slews grid onto physical VSync anchor after 3 blocking-EndFrame fast waits");
        check(slews_after_recovery.load()==0,"steamframe end-paced disengages immediately once xrWaitFrame resumes blocking");
        check(f.handoffs.size()==11,"all 11 steamframe frames handed off");
        // Frames 5..8 (indices 4..7) run with short 3.5 ms EndFrames while
        // xrWaitFrame still returns in 0 ms; grid pacing must prevent bursts.
        for(std::size_t i=4;i<=7;++i) {
            check(f.handoffs[i]-f.handoffs[i-1]>=period*3/4,
                "steamframe end-paced prevents <3/4P bursts when EndFrame shortens");
        }
        xr_ok(f.transport->destroy_swapchain(chain),"steamframe end-paced destroy");
        independent_fixture_steamvr=false;
        independent_fixture_mode=false;
        period=saved_period;
        std::puts("Independent Steam Frame blocking-EndFrame grid pacing and recovery PASS");
    }
    // 2. Independent passthrough admission (!clean_bypass && passthrough_admission):
    //    FG OFF + NR/effects ON must still apply pending<1 backpressure before
    //    the next game render and wake immediately when FG turns back ON.
    {
        independent_fixture_mode=true;
        Fixture f(true,true,{},true);
        f.throttled=false;
        auto chain=f.make_chain();
        f.transport->set_clean_bypass(false);
        f.transport->set_passthrough_admission(true);
        check(!f.transport->clean_bypass_enabled() && f.transport->passthrough_admission_enabled(),
            "passthrough admission enabled independently of clean_bypass");
        f.write(chain,91);
        f.begin_virtual();
        xr_ok(f.submit(chain,1),"passthrough admission frame 1");
        f.wait_entered();
        auto wait2=std::async(std::launch::async,[&]{
            XrFrameState prediction{XR_TYPE_FRAME_STATE};
            return f.transport->wait_frame(nullptr,&prediction);
        });
        check(wait2.wait_for(40ms)==std::future_status::timeout,
            "passthrough admission blocks second WaitFrame while frame 1 is pending");
        f.unblock();
        check(wait2.wait_for(2s)==std::future_status::ready,"delivery of frame 1 releases blocked passthrough WaitFrame");
        xr_ok(wait2.get(),"passthrough admission frame 2 Wait");
        xr_ok(f.transport->begin_frame(nullptr),"passthrough admission frame 2 Begin");
        f.write(chain,92);
        xr_ok(f.submit(chain,2),"passthrough admission frame 2");
        f.wait_count(2);
        // Block frame 3 and toggle passthrough_admission OFF (FG turning ON live).
        xr_ok(f.transport->drain(),"passthrough admission drain 1-2");
        f.transport->stop();
        xr_ok(f.transport->destroy_swapchain(chain),"passthrough admission destroy 1");
        independent_fixture_mode=false;
    }
    {
        independent_fixture_mode=true;
        Fixture f(true,true,{},true);
        f.throttled=false;
        auto chain=f.make_chain();
        f.transport->set_clean_bypass(false);
        f.transport->set_passthrough_admission(true);
        f.write(chain,93);
        f.begin_virtual();
        xr_ok(f.submit(chain,3),"passthrough admission frame 3");
        f.wait_entered();
        auto wait4=std::async(std::launch::async,[&]{
            XrFrameState prediction{XR_TYPE_FRAME_STATE};
            return f.transport->wait_frame(nullptr,&prediction);
        });
        check(wait4.wait_for(40ms)==std::future_status::timeout,
            "passthrough admission blocks second WaitFrame while frame 3 is pending");
        f.transport->set_passthrough_admission(false);
        check(wait4.wait_for(1s)==std::future_status::ready,
            "disabling passthrough admission wakes blocked WaitFrame immediately before frame 3 finishes");
        xr_ok(wait4.get(),"passthrough admission frame 4 Wait after disable");
        f.unblock();
        xr_ok(f.transport->drain(),"passthrough admission drain 3");
        f.transport->stop();
        xr_ok(f.transport->destroy_swapchain(chain),"passthrough admission destroy 2");
        independent_fixture_mode=false;
        std::puts("Independent passthrough admission backpressure (FG off + NR on) PASS");
    }
    // 3. Steam Frame 72 Hz clean_bypass after transient sub-cap starve:
    //    must never chain speculative discards into empty EndFrames, must keep
    //    steamvr_end_paced_grid engaged to prevent bursts when EndFrame shortens,
    //    and must exit sub-cap mode once superseding triggers.
    {
        const auto saved_period=period;
        period=13'888'889; // 72 Hz
        independent_fixture_mode=true;
        independent_fixture_steamvr=true;
        Fixture f(true,true,[](unsigned){return 0;},true,true,false,8,false,true);
        f.throttled=false;
        f.physical_clock_streaming=true;
        f.prediction_horizon_ns=4*period;
        f.advance_prediction_by_period=true;
        f.end_work_us=[](unsigned delivered) -> int {
            return delivered<=5 ? 10'000 : 3'500;
        };
        std::atomic<unsigned> superseded_count{0};
        f.diagnostic_work=[&](int stage,std::uint64_t,std::int64_t) {
            if(stage==112)++superseded_count;
        };
        f.transport->set_clean_bypass(true);
        const auto chain=f.make_chain();
        f.unblock();
        f.write(chain,50);
        f.begin_virtual();
        xr_ok(f.submit(chain,1),"steamframe clean_bypass initial frame");
        f.wait_count(1);
        // Pause ~35 ms (> 72 Hz period) to trigger transient sub-cap starve.
        std::this_thread::sleep_for(35ms);
        // Submit 16 fast frames spaced ~5 ms apart (faster than 72 Hz).
        for(unsigned k=2;k<=17;++k) {
            XrFrameState prediction{XR_TYPE_FRAME_STATE};
            xr_ok(f.transport->wait_frame(nullptr,&prediction),"steamframe clean_bypass fast Wait");
            xr_ok(f.transport->begin_frame(nullptr),"steamframe clean_bypass fast Begin");
            f.write(chain,50+k);
            xr_ok(f.submit(chain,float(k)),"steamframe clean_bypass fast submit");
            std::this_thread::sleep_for(5ms);
        }
        // Snapshot burst handoffs after parking frame 97 inside real.end(),
        // then overlap frames 98 and 99 while clean_subcap_active is latched so
        // superseding fires and clears sub-cap mode immediately.
        unsigned ends_before{};
        {std::scoped_lock lock(f.mutex);f.block_end=true;f.end_entered=false;}
        {
            XrFrameState prediction{XR_TYPE_FRAME_STATE};
            xr_ok(f.transport->wait_frame(nullptr,&prediction),"steamframe clean_bypass overlap Wait 97");
            xr_ok(f.transport->begin_frame(nullptr),"steamframe clean_bypass overlap Begin 97");
            f.write(chain,97);
            xr_ok(f.submit(chain,97),"steamframe clean_bypass overlap submit 97");
        }
        f.wait_entered();
        const auto empty_count=f.empty_ends.load();
        const auto handoffs=f.handoffs;
        {std::scoped_lock lock(f.mutex);ends_before=f.real_ends;}
        for(unsigned k=98;k<=99;++k) {
            auto w=std::async(std::launch::async,[&]{
                XrFrameState prediction{XR_TYPE_FRAME_STATE};
                return f.transport->wait_frame(nullptr,&prediction);
            });
            check(w.wait_for(200ms)==std::future_status::ready,"steamframe clean_bypass subcap overlaps frame");
            xr_ok(w.get(),"steamframe clean_bypass overlap Wait");
            xr_ok(f.transport->begin_frame(nullptr),"steamframe clean_bypass overlap Begin");
            f.write(chain,k);
            xr_ok(f.submit(chain,float(k)),"steamframe clean_bypass overlap submit");
        }
        std::this_thread::sleep_for(30ms);
        f.unblock();
        f.wait_count(ends_before+2);
        // Immediately park frame 100 and confirm pending<1 backpressure is restored.
        {std::scoped_lock lock(f.mutex);f.block_end=true;f.end_entered=false;}
        {
            XrFrameState prediction{XR_TYPE_FRAME_STATE};
            xr_ok(f.transport->wait_frame(nullptr,&prediction),"steamframe clean_bypass bp Wait 1");
            xr_ok(f.transport->begin_frame(nullptr),"steamframe clean_bypass bp Begin 1");
            f.write(chain,100);
            xr_ok(f.submit(chain,100),"steamframe clean_bypass bp submit 1");
        }
        f.wait_entered();
        auto bp_wait=std::async(std::launch::async,[&]{
            XrFrameState prediction{XR_TYPE_FRAME_STATE};
            return f.transport->wait_frame(nullptr,&prediction);
        });
        const auto bp_status=bp_wait.wait_for(40ms);
        f.unblock();
        check(bp_wait.wait_for(2s)==std::future_status::ready,"steamframe clean_bypass bp Wait 2 completes");
        xr_ok(bp_wait.get(),"steamframe clean_bypass bp Wait 2");
        xr_ok(f.transport->drain(),"steamframe clean_bypass final drain");
        f.transport->stop();
        xr_ok(f.transport->destroy_swapchain(chain),"steamframe clean_bypass destroy");
        independent_fixture_steamvr=false;
        independent_fixture_mode=false;
        period=saved_period;
        check(empty_count==0,"steamframe clean_bypass emits zero 0-layer empty EndFrames");
        check(handoffs.size()>=8,"steamframe clean_bypass delivers >= 8 frames without collapsing");
        // Deliveries after the 5th blocking 10ms EndFrame run at 3.5ms; grid
        // pacing must prevent <3/4P bursts while xrWaitFrame returns in 0ms.
        for(std::size_t i=6;i<handoffs.size();++i) {
            check(handoffs[i]-handoffs[i-1]>=period*3/4,
                "steamframe clean_bypass keeps steamvr_end_paced_grid engaged and prevents bursts");
        }
        check(superseded_count.load()>=1,"steamframe clean_bypass superseded overlapped frame");
        check(bp_status==std::future_status::timeout,"steamframe clean_bypass restores pending<1 backpressure after superseding");
        std::puts("Independent Steam Frame clean_bypass anti-collapse and backpressure recovery PASS");
    }
}

void independent_v1350_pimax_and_grace_test() {
    const auto saved_period=period;
    period=11'111'111; // 90 Hz
    // 1. Pimax wake-jitter-absorbing pre-Begin cushion:
    //    normal blocking wakes hold ~2.0 ms before xrBeginFrame, while a +2.4 ms
    //    late wake shrinks the hold toward 0 ms to absorb CreateWaitableTimerW jitter.
    {
        independent_fixture_mode=true;
        independent_fixture_pimax=true;
        std::int64_t pimax_grid_origin{};
        auto pimax_wait=[&](unsigned n) -> int {
            if(n==1)return 0;
            const auto now=ns();
            if(!pimax_grid_origin)pimax_grid_origin=now+8'000'000;
            const auto target=pimax_grid_origin+static_cast<std::int64_t>(n-2)*period+(n==5?2'400'000:0);
            return static_cast<int>(std::max<std::int64_t>(2'000,(target-now)/1000));
        };
        Fixture f(true,true,pimax_wait,false,true,false,8,false);
        f.throttled=false;
        f.prediction_horizon_ns=3*period;
        f.advance_prediction_by_period=true;
        const auto chain=f.make_chain();
        f.unblock();
        for(unsigned k=1;k<=6;++k) {
            f.write(chain,20*(k+1));f.begin_virtual();
            xr_ok(f.submit(chain,float(k)),"Pimax cushion frame");
        }
        f.wait_count(6);
        xr_ok(f.transport->drain(),"Pimax cushion drain");
        const auto active_empty_ends=f.empty_ends.load();
        f.transport->stop();
        check(f.native_wait_to_end.size()==6,"Pimax delivered all 6 frames");
        check(f.discarded_clocks.load()==0 && active_empty_ends==0,"Pimax cushion has zero discards and zero blank frames");
        check(f.native_wait_to_end[2]>=1'200'000 && f.native_wait_to_end[2]<=3'500'000,
            "Pimax normal blocking wake holds ~2ms pre-Begin cushion");
        check(f.native_wait_to_end[3]>=1'200'000 && f.native_wait_to_end[3]<=3'500'000,
            "Pimax steady blocking wake maintains ~2ms pre-Begin cushion");
        check(f.native_wait_to_end[4]<1'000'000,
            "Pimax +2.4ms late wake shrinks pre-Begin cushion to absorb wake jitter");
        check(f.pixels==std::vector<unsigned>({40,60,80,100,120,140}),"Pimax cushion exact pixels");
        xr_ok(f.transport->destroy_swapchain(chain),"Pimax cushion destroy");
        independent_fixture_pimax=false;
        independent_fixture_mode=false;
        std::printf("v1350 Pimax cushion: normal=%.2fms/%.2fms late=%.2fms PASS\n",
            f.native_wait_to_end[2]/1e6,f.native_wait_to_end[3]/1e6,f.native_wait_to_end[4]/1e6);
    }
    // 2. Bounded grace wait before held replay (both standard and guided_late
    //    DLSS-G/FSR3/Hybrid): a fresh frame arriving ~0.4 ms after a blocking
    //    xrWaitFrame wakes must deliver fresh with 0 replays, while sustained
    //    idle still replays promptly instead of sleeping out the 10.8 ms window.
    for(bool guided:{false,true}) {
        independent_fixture_mode=true;
        independent_fixture_late_readiness=guided;
        std::mutex wake_mutex;
        std::condition_variable wake_cv;
        bool wait2_returned=false;
        Fixture f(true,true,[](unsigned n){return n>1?9'000:0;},false,true,false,8,false);
        f.throttled=false;
        f.wait_return_callback=[&](unsigned n) {
            if(n==2) {
                {std::scoped_lock lock(wake_mutex);wait2_returned=true;}
                wake_cv.notify_all();
            }
        };
        const auto chain=f.make_chain();
        f.unblock();
        f.write(chain,55);f.begin_virtual();
        xr_ok(f.submit(chain,1),"grace seed frame");
        f.wait_count(1);
        xr_ok(f.transport->drain(),"grace seed drain");
        // Pre-render frame 2 pixels before Wait #2 returns, then submit 0.4ms after Wait #2 wakes.
        f.write(chain,99);f.begin_virtual();
        {
            std::unique_lock lock(wake_mutex);
            check(wake_cv.wait_for(lock,2s,[&]{return wait2_returned;}),"Wait #2 returned");
        }
        const auto delay_until=ns()+400'000;
        while(ns()<delay_until)YieldProcessor();
        xr_ok(f.submit(chain,2),"sub-ms late fresh frame inside grace wait");
        f.wait_count(2);
        const auto replays_at_delivery=f.replayed_ends.load();
        // Verify sustained idle still replays promptly (~10.5ms cadence, >=3 in 55ms)
        // rather than sleeping ~10.8ms+9ms=20ms per cycle on guided_late.
        std::this_thread::sleep_for(55ms);
        const auto replays_after_idle=f.replayed_ends.load();
        f.transport->stop();
        check(replays_at_delivery==0,"sub-ms late fresh frame inside grace wait must deliver fresh with 0 replays");
        check(replays_after_idle>=3,"sustained idle must replay promptly (~1P) on both standard and guided_late sessions");
        check(f.pixels==std::vector<unsigned>({55,99}),"grace wait exact pixels");
        xr_ok(f.transport->destroy_swapchain(chain),"grace wait destroy");
        independent_fixture_late_readiness=false;
        independent_fixture_mode=false;
        std::printf("v1350 bounded replay grace (guided=%d): replays_on_late_fresh=%u idle_replays=%u PASS\n",
            guided?1:0,replays_at_delivery,replays_after_idle);
    }
    // 3. Pimax late-wake replay grace: even when a blocking Pimax wake lands
    //    +2.4 ms past pimax_wake_anchor (shrinking pre-Begin cushion to 0 ms),
    //    a fresh frame arriving ~2.5 ms later must still deliver fresh with
    //    0 replays rather than falling through to 0 ms grace.
    {
        independent_fixture_mode=true;
        independent_fixture_pimax=true;
        std::mutex wake_mutex;
        std::condition_variable wake_cv;
        bool wait5_returned=false;
        std::int64_t pimax_grid_origin{};
        auto pimax_wait=[&](unsigned n) -> int {
            if(n==1)return 0;
            const auto now=ns();
            if(!pimax_grid_origin)pimax_grid_origin=now+8'000'000;
            const auto target=pimax_grid_origin+static_cast<std::int64_t>(n-2)*period+(n==5?2'400'000:0);
            return static_cast<int>(std::max<std::int64_t>(2'000,(target-now)/1000));
        };
        Fixture f(true,true,pimax_wait,false,true,false,8,false);
        f.throttled=false;
        f.prediction_horizon_ns=3*period;
        f.advance_prediction_by_period=true;
        f.wait_return_callback=[&](unsigned n) {
            if(n==5) {
                {std::scoped_lock lock(wake_mutex);wait5_returned=true;}
                wake_cv.notify_all();
            }
        };
        const auto chain=f.make_chain();
        f.unblock();
        for(unsigned k=1;k<=4;++k) {
            f.write(chain,20*(k+1));f.begin_virtual();
            xr_ok(f.submit(chain,float(k)),"Pimax late-grace seed frame");
        }
        f.wait_count(4);
        xr_ok(f.transport->drain(),"Pimax late-grace seed drain");
        f.write(chain,120);f.begin_virtual();
        {
            std::unique_lock lock(wake_mutex);
            check(wake_cv.wait_for(lock,2s,[&]{return wait5_returned;}),"Pimax Wait #5 returned");
        }
        const auto delay_until=ns()+2'500'000;
        while(ns()<delay_until)YieldProcessor();
        xr_ok(f.submit(chain,5),"2.5ms late fresh frame after late Pimax wake");
        f.wait_count(5);
        const auto replays_at_delivery=f.replayed_ends.load();
        std::this_thread::sleep_for(55ms);
        const auto replays_after_idle=f.replayed_ends.load();
        f.transport->stop();
        check(replays_at_delivery==0,"Pimax late wake must still catch 2.5ms-late fresh frame with 0 replays");
        check(replays_after_idle>=2,"Pimax sustained idle must still replay promptly");
        check(f.pixels==std::vector<unsigned>({40,60,80,100,120}),"Pimax late-grace exact pixels");
        xr_ok(f.transport->destroy_swapchain(chain),"Pimax late-grace destroy");
        independent_fixture_pimax=false;
        independent_fixture_mode=false;
        std::printf("Pimax late-wake replay grace: replays_on_2.5ms_late=%u idle_replays=%u PASS\n",
            replays_at_delivery,replays_after_idle);
    }
    period=saved_period;
}

void independent_v1353_vdxr_blocking_grace_test() {
    const auto saved_period=period;
    period=13'888'888; // 72 Hz VDXR
    independent_fixture_mode=true;
    independent_fixture_vdxr=true;
    std::mutex wake_mutex;
    std::condition_variable wake_cv;
    bool wait4_returned=false;
    std::atomic<std::int64_t> wait_returned_at{};
    // Model AnderK's VDXR 72Hz behavior: xrWaitFrame returns after ~2ms
    // (running-start escape), while xrEndFrame blocks until ~12.5ms after
    // wait_return (~10.5ms block when submitted immediately).
    Fixture f(true,true,[](unsigned n){return n>1?2'000:0;},false,true,false,8,false);
    f.throttled=false;
    f.wait_return_callback=[&](unsigned n) {
        wait_returned_at.store(ns(),std::memory_order_release);
        if(n==4) {
            {std::scoped_lock lock(wake_mutex);wait4_returned=true;}
            wake_cv.notify_all();
        }
    };
    f.end_block_callback=[&](std::int64_t enter_ns) {
        const auto w=wait_returned_at.load(std::memory_order_acquire);
        const auto target_done=(w>0?w:enter_ns)+10'500'000;
        const auto remain=target_done-ns();
        if(remain>1'000'000)std::this_thread::sleep_for(std::chrono::nanoseconds(remain-500'000));
        while(ns()<target_done)YieldProcessor();
    };
    const auto chain=f.make_chain();
    f.unblock();
    // Seed 3 blocking VDXR frames so vdxr_end_block_ns EMA learns the ~10.5ms block.
    for(unsigned k=1;k<=3;++k) {
        f.write(chain,40+k*10);f.begin_virtual();
        xr_ok(f.submit(chain,float(k)),"VDXR grace seed frame");
        f.wait_count(k);
        xr_ok(f.transport->drain(),"VDXR grace seed drain");
    }
    // Pre-render frame 4, wait for Wait #4 to wake, then submit 3.5ms late
    // (past v1350's 1.5ms fixed grace, well inside VDXR's ~10.5ms end block).
    f.write(chain,99);f.begin_virtual();
    {
        std::unique_lock lock(wake_mutex);
        check(wake_cv.wait_for(lock,2s,[&]{return wait4_returned;}),"VDXR Wait #4 returned");
    }
    const auto delay_until=ns()+3'500'000;
    while(ns()<delay_until)YieldProcessor();
    xr_ok(f.submit(chain,4),"3.5ms late fresh frame inside VDXR blocking-end grace");
    f.wait_count(4);
    const auto replays_at_delivery=f.replayed_ends.load();
    // Sustained idle must still fall back to held replay at ~1P cadence.
    std::this_thread::sleep_for(55ms);
    const auto replays_after_idle=f.replayed_ends.load();
    f.transport->stop();
    check(replays_at_delivery==0,"VDXR adaptive grace must catch 3.5ms-late fresh frame with 0 replays");
    check(replays_after_idle>=2,"VDXR sustained idle must still replay promptly inside refresh budget");
    check(f.pixels==std::vector<unsigned>({50,60,70,99}),"VDXR adaptive grace exact pixels");
    xr_ok(f.transport->destroy_swapchain(chain),"VDXR adaptive grace destroy");
    independent_fixture_vdxr=false;
    independent_fixture_mode=false;
    period=saved_period;
    std::printf("v1353 VDXR blocking-end adaptive grace: replays_on_3.5ms_late=%u idle_replays=%u PASS\n",
        replays_at_delivery,replays_after_idle);
    // 2. VDXR blocking-wait (eCost ~1.4ms < 2.5ms, wCost ~12ms): a transient
    //    4.5ms-late fresh frame must still deliver fresh with 0 replays, while
    //    sustained idle drops back to fast ~1P heartbeat cadence after 1 replay.
    {
        period=13'888'888;
        independent_fixture_mode=true;
        independent_fixture_vdxr=true;
        std::mutex wake_mutex2;
        std::condition_variable wake_cv2;
        bool wait3_returned=false,wait4_returned2=false;
        std::int64_t wait3_returned_at=0,wait4_returned_at2=0;
        Fixture f2(true,true,[](unsigned n){return n>1?12'000:0;},false,true,false,8,false);
        f2.throttled=false;
        f2.wait_return_callback=[&](unsigned n) {
            if(n==3) {
                {std::scoped_lock lock(wake_mutex2);wait3_returned=true;wait3_returned_at=ns();}
                wake_cv2.notify_all();
            } else if(n==4) {
                {std::scoped_lock lock(wake_mutex2);wait4_returned2=true;wait4_returned_at2=ns();}
                wake_cv2.notify_all();
            }
        };
        const auto chain2=f2.make_chain();
        f2.unblock();
        for(unsigned k=1;k<=2;++k) {
            f2.write(chain2,40+k*10);f2.begin_virtual();
            xr_ok(f2.submit(chain2,float(k)),"VDXR blocking-wait seed frame");
            f2.wait_count(k);
            xr_ok(f2.transport->drain(),"VDXR blocking-wait seed drain");
        }
        const auto load_seed=f2.transport->independent_load();
        f2.write(chain2,99);f2.begin_virtual();
        std::int64_t delay_until2=0;
        {
            std::unique_lock lock(wake_mutex2);
            check(wake_cv2.wait_for(lock,2s,[&]{return wait3_returned;}),"VDXR blocking-wait Wait #3 returned");
            delay_until2=wait3_returned_at+2'200'000;
        }
        while(ns()<delay_until2)YieldProcessor();
        xr_ok(f2.submit(chain2,3),"2.2ms late fresh frame on VDXR blocking-wait");
        f2.wait_count(3);
        const auto load_mild=f2.transport->independent_load();
        const auto replays_at_delivery2=f2.replayed_ends.load();
        // Wait for Wait #4 and submit 5.0ms late (crowding VDXR's 8.33ms transient
        // grace ceiling >= 5.0ms, leaving ~3.3ms for D3D12 copy + preparer):
        // must still deliver fresh with 0 replays AND increment severe_starved
        // so cushion can arm proactively before replay.
        f2.write(chain2,111);f2.begin_virtual();
        std::int64_t delay_until3=0;
        {
            std::unique_lock lock(wake_mutex2);
            check(wake_cv2.wait_for(lock,2s,[&]{return wait4_returned2;}),"VDXR blocking-wait Wait #4 returned");
            delay_until3=wait4_returned_at2+5'000'000;
        }
        while(ns()<delay_until3)YieldProcessor();
        xr_ok(f2.submit(chain2,4),"5.0ms late fresh frame crowding VDXR grace ceiling");
        f2.wait_count(4);
        const auto load_severe=f2.transport->independent_load();
        const auto replays_at_delivery3=f2.replayed_ends.load();
        std::this_thread::sleep_for(65ms);
        const auto replays_after_idle2=f2.replayed_ends.load();
        f2.transport->stop();
        check(replays_at_delivery2==0 && replays_at_delivery3==0,"VDXR blocking-wait must catch 2.2ms and 5.0ms late fresh frames with 0 replays");
        check(load_mild.starved>load_seed.starved && load_mild.severe_starved==load_seed.severe_starved,"VDXR 2.2ms transient grace save must record starved without severe_starved");
        check(load_severe.severe_starved>load_mild.severe_starved,"VDXR 5.0ms grace save crowding ceiling must record severe_starved");
        check(replays_after_idle2>=2,"VDXR sustained idle must drop back to fast heartbeat cadence");
        check(f2.pixels==std::vector<unsigned>({50,60,99,111}),"VDXR blocking-wait grace exact pixels");
        xr_ok(f2.transport->destroy_swapchain(chain2),"VDXR blocking-wait grace destroy");
        independent_fixture_vdxr=false;
        independent_fixture_mode=false;
        period=saved_period;
        std::printf("VDXR blocking-wait transient grace: replays_on_2.2ms_and_5.0ms_late=%u/%u mild_starved=%llu/%llu severe=%llu idle_replays=%u PASS\n",
            replays_at_delivery2,replays_at_delivery3,
            static_cast<unsigned long long>(load_mild.starved),
            static_cast<unsigned long long>(load_mild.severe_starved),
            static_cast<unsigned long long>(load_severe.severe_starved),
            replays_after_idle2);
    }
}

void vram_opt_runtime_tests() {
    // 1) Item #1: native_1x1_sink creates a 1x1 real runtime depth swapchain
    // while giving full-size private depth textures to the app and stripping
    // depth forwarding in end_frame.
    {
        independent_fixture_mode = true;
        Fixture f(true, true, {}, true, true, false, 8, false);
        f.unblock();
        auto color = f.make_chain();
        XrSwapchainCreateInfo depth_ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        depth_ci.usageFlags = XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
        depth_ci.format = DXGI_FORMAT_D32_FLOAT;
        depth_ci.sampleCount = 1;
        depth_ci.width = 64;
        depth_ci.height = 64;
        depth_ci.faceCount = 1;
        depth_ci.arraySize = 1;
        depth_ci.mipCount = 1;
        XrSwapchain depth_handle = XR_NULL_HANDLE;
        xr_ok(f.transport->create_swapchain(
            &depth_ci, &depth_handle, D3D12_RESOURCE_STATE_DEPTH_WRITE, 3,
            XR_NULL_HANDLE, nullptr, 0, false, true, false),
            "create native_1x1_sink depth swapchain");
        // Verify app-visible private depth images have full 64x64 size.
        std::array<XrSwapchainImageD3D12KHR, 3> app_depth{};
        for (auto& img : app_depth) img = {XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR};
        unsigned count = 0;
        xr_ok(f.transport->enumerate_images(depth_handle, 3, &count,
            reinterpret_cast<XrSwapchainImageBaseHeader*>(app_depth.data())), "enumerate private depth");
        check(count == 3 && app_depth[0].texture != nullptr, "native_1x1_sink enumerated 3 private depth images");
        const auto app_desc = app_depth[0].texture->GetDesc();
        check(app_desc.Width == 64 && app_desc.Height == 64, "app-visible depth must keep full 64x64 dimensions");
        // Verify real runtime depth swapchain was shrunk to 1x1.
        auto mapping = f.transport->native_swapchain_mapping();
        check(bool(mapping), "native swapchain mapping available");
        const auto found = std::find_if(mapping->begin(), mapping->end(),
            [&](const auto& m) { return m.handle == depth_handle; });
        check(found != mapping->end() && f.chains.count(found->native) == 1, "native depth sink tracked");
        const auto native_desc = f.chains.at(found->native).d12[0]->GetDesc();
        check(native_desc.Width == 1 && native_desc.Height == 1, "real runtime depth sink must be shrunk to 1x1");
        // Acquire/wait/release depth + submit projection referencing depth; end_frame must strip depth cleanly.
        unsigned di = 0;
        XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO}; wi.timeout = XR_INFINITE_DURATION;
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xr_ok(f.transport->acquire_image(depth_handle, &ai, &di), "acquire depth");
        xr_ok(f.transport->wait_image(depth_handle, &wi), "wait depth");
        xr_ok(f.transport->release_image(depth_handle, &ri), "release depth");
        f.write(color, 77);
        f.begin_virtual();
        XrCompositionLayerDepthInfoKHR depth_info{XR_TYPE_COMPOSITION_LAYER_DEPTH_INFO_KHR};
        depth_info.subImage = {depth_handle, {{0, 0}, {64, 64}}, 0};
        depth_info.minDepth = 0.0f; depth_info.maxDepth = 1.0f;
        depth_info.nearZ = 0.1f; depth_info.farZ = 100.0f;
        XrCompositionLayerProjectionView view{XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        view.next = &depth_info;
        view.pose.orientation.w = 1; view.pose.position.x = 3.0f;
        view.subImage.swapchain = color; view.subImage.imageRect.extent = {1, 1};
        XrCompositionLayerProjection proj{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        proj.space = reinterpret_cast<XrSpace>(9); proj.viewCount = 1; proj.views = &view;
        const auto* layer = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&proj);
        XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
        end.displayTime = epoch + ns(); end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        end.layerCount = 1; end.layers = &layer;
        xr_ok(f.transport->end_frame(&end), "end_frame with local_only_depth");
        xr_ok(f.transport->drain(), "drain after local_only_depth");
        check(f.pixels == std::vector<unsigned>{77}, "color pixel preserved when local_only_depth stripped");
        f.transport->stop();
        xr_ok(f.transport->destroy_swapchain(depth_handle), "destroy depth");
        xr_ok(f.transport->destroy_swapchain(color), "destroy color");
        independent_fixture_mode = false;
    }

    // 2) Item #3: external_backing pooled D3D12 virtual swapchain allocates 0
    // private textures, copies directly from an external ALLOW_SIMULTANEOUS_ACCESS
    // texture via release_external_image12, and drops keepalive after copy completion.
    {
        independent_fixture_mode = true;
        Fixture f(true, true, {}, true, true, false, 8, false);
        f.unblock();
        auto source = f.make_chain();
        XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        ci.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        ci.sampleCount = 1; ci.width = 1; ci.height = 1;
        ci.faceCount = 1; ci.arraySize = 1; ci.mipCount = 1;
        XrSwapchain ext_chain = XR_NULL_HANDLE;
        xr_ok(f.transport->create_swapchain(
            &ci, &ext_chain, D3D12_RESOURCE_STATE_COMMON, 1,
            source, nullptr, 0, false, false, true),
            "create external_backing virtual chain");
        XrSwapchainImageD3D12KHR img{XR_TYPE_SWAPCHAIN_IMAGE_D3D12_KHR};
        unsigned count = 0;
        xr_ok(f.transport->enumerate_images(ext_chain, 1, &count,
            reinterpret_cast<XrSwapchainImageBaseHeader*>(&img)), "enumerate external_backing");
        check(count == 1 && img.texture == nullptr, "external_backing must allocate 0 private textures");

        // Create external COMMON-state ALLOW_SIMULTANEOUS_ACCESS texture painted to 0x5A (90).
        D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC desc{};
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = 1; desc.Height = 1; desc.DepthOrArraySize = 1; desc.MipLevels = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; desc.SampleDesc.Count = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
        ComPtr<ID3D12Resource> external_tex;
        ok(f.device12->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr, IID_PPV_ARGS(&external_tex)), "create external tex");
        ComPtr<ID3D12DescriptorHeap> rtv_heap;
        D3D12_DESCRIPTOR_HEAP_DESC rhd{}; rhd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; rhd.NumDescriptors = 1;
        ok(f.device12->CreateDescriptorHeap(&rhd, IID_PPV_ARGS(&rtv_heap)), "external rtv heap");
        f.device12->CreateRenderTargetView(external_tex.Get(), nullptr, rtv_heap->GetCPUDescriptorHandleForHeapStart());
        f.commands([&](ID3D12GraphicsCommandList* list) {
            const float color[] = {90.0f / 255.0f, 0.0f, 0.0f, 1.0f};
            list->ClearRenderTargetView(rtv_heap->GetCPUDescriptorHandleForHeapStart(), color, 0, nullptr);
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {external_tex.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON};
            list->ResourceBarrier(1, &b);
        });
        f.gpu_wait();
        ComPtr<ID3D12Fence> ready_fence;
        ok(f.device12->CreateFence(1, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&ready_fence)), "external ready fence");

        auto alive = std::make_shared<std::atomic_bool>(true);
        std::shared_ptr<void> keepalive(alive.get(), [alive](void*) { alive->store(false); });
        unsigned idx = 0;
        XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO}; wi.timeout = XR_INFINITE_DURATION;
        XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        xr_ok(f.transport->acquire_image(ext_chain, &ai, &idx), "acquire external");
        xr_ok(f.transport->wait_image(ext_chain, &wi), "wait external");
        xr_ok(f.transport->release_external_image12(ext_chain, &ri, idx, external_tex.Get(),
            ready_fence.Get(), 1, std::move(keepalive)), "release_external_image12");
        check(alive->load(), "keepalive must remain alive while external image is published");
        f.begin_virtual();
        xr_ok(f.submit(ext_chain, 7.0f), "submit external_backing frame");
        xr_ok(f.transport->drain(), "drain external_backing frame");
        check(f.pixels == std::vector<unsigned>{90} && f.positions == std::vector<float>{7.0f},
            "external_backing must copy exact pixels from pinned external texture");
        // Re-acquiring drops the previous published keepalive immediately.
        xr_ok(f.transport->acquire_image(ext_chain, &ai, &idx), "re-acquire external");
        check(!alive->load(), "re-acquire after completed copy must drop previous external keepalive");
        xr_ok(f.transport->wait_image(ext_chain, &wi), "re-wait external");
        xr_ok(f.transport->release_image(ext_chain, &ri), "re-release external");
        f.transport->stop();
        xr_ok(f.transport->destroy_swapchain(ext_chain), "destroy external");
        xr_ok(f.transport->destroy_swapchain(source), "destroy source");
        independent_fixture_mode = false;
    }
    std::puts("VRAM opt runtime tests (native_1x1_sink depth + external_backing 0-alloc direct history) PASS");
}

int main(int argc,char** argv){
    if(argc>1 && std::string_view(argv[1])=="vram-opt") {vram_opt_runtime_tests();return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-steamframe-end-paced") {independent_steamframe_end_paced_test();return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-v1353-vdxr-blocking-grace") {independent_v1353_vdxr_blocking_grace_test();return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-v1350-pimax-and-grace") {independent_v1350_pimax_and_grace_test();return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-fast-wait-no-latch") {independent_fast_wait_no_latch_test();return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-phase3-runtime-polish") {independent_phase3_runtime_polish_test();return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-phase2-gpu-handoff") {independent_phase2_gpu_handoff_test();return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-serial-pacing") {independent_serial_pacing_test(true);independent_serial_pacing_test(false);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-steamlink-serial") {independent_steamlink_serial_pacing_test();return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-d11-depth-swapchain") {independent_d11_depth_swapchain_test();return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-superseded-expiry") {independent_superseded_expiry_test(true);independent_superseded_expiry_test(false);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-steamvr-idle") {independent_steamvr_idle_recovery_test(true);independent_steamvr_idle_recovery_test(false);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-expired-renewal") {independent_expired_renewal_test(true);independent_expired_renewal_test(false);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-vdxr-window-extend") {independent_vdxr_window_extend_test(true);independent_vdxr_window_extend_test(false);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-duplicate-prediction") {independent_duplicate_prediction_no_skip_test(true);independent_duplicate_prediction_no_skip_test(false);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-late-guided-window") {independent_late_guided_window_test();return 0;}
    if(argc>1 && std::string_view(argv[1])=="generation-create") {for(unsigned transition=0;transition<3;++transition)background_pool_creation(transition);return 0;}
    if(argc>1 && std::string_view(argv[1])=="ui-ready") {optional_ui_ready_image(true,true);optional_ui_ready_image(false,true);optional_ui_ready_image(true,false);return 0;}
    if(argc>1 && std::string_view(argv[1])=="startup-learning") {independent_copy_queue_learning();independent_initialization_learning();return 0;}
    if(argc>1 && std::string_view(argv[1])=="source-recovery") {independent_source_recovery();return 0;}
    if(argc>1 && std::string_view(argv[1])=="ui-learning") {optional_creation_learning(true);return 0;}
    if(argc>1 && std::string_view(argv[1])=="ui-create") {
        for(bool d12:{true,false}) {
            for(unsigned transition=0;transition<3;++transition)optional_creation_progress(d12,transition);
            optional_creation_learning(d12);
        }
        return 0;
    }
    if(argc>1 && std::string_view(argv[1])=="independent-batch-accounting"){for(bool handoff:{false,true})independent_residence_accounting_test(handoff);return 0;}
    if(argc>1 && std::string_view(argv[1])=="native-image-state"){native_image_state_checks();return 0;}
    if(argc>1 && std::string_view(argv[1])=="d11-early-begin") {d11_early_begin_test();return 0;}
    if(argc>1 && std::string_view(argv[1])=="d11-copy-interruption") {d11_copy_interruption_test();return 0;}
    if(argc>1 && std::string_view(argv[1])=="d11-binding-context-handoff") {
        d11_binding_context_handoff_test(true);d11_binding_context_handoff_test(false);
        std::puts("Independent D3D11 binding submission, native pixels/pose and exact GPU retirement PASS");
        return 0;
    }
    if(argc>1 && std::string_view(argv[1])=="binding-queue-handoff"){
        binding_queue_handoff_test(true);binding_queue_handoff_test(false);
        native_image_acquire_ordering_test(true);native_image_acquire_ordering_test(false);
        return 0;
    }
    if(argc>1 && std::string_view(argv[1])=="legacy-optical-clock"){for(bool directed:{false,true})optical_tagged_clock_checks(directed);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-startup"){independent_startup_session_test(true);independent_startup_session_test(false);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-copy-pipeline"){for(bool cancel:{false,true})for(bool diagnostics:{true,false})independent_copy_pipeline_test(cancel,diagnostics);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-native-preparation"){for(bool d12:{true,false})for(bool cancel:{false,true})independent_native_preparation_test(d12,cancel);publication_lane_budget_test(true);publication_lane_budget_test(false);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-native-wait"){for(bool d12:{true,false})for(bool cancel:{false,true})independent_wait_overlap(d12,cancel);independent_wait_failure();return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-d11-delivery"){independent_d11_delivery_test();return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-d11-delivery-owned"){independent_d11_delivery_test(true);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-auto-d12") {independent_auto_buffer_test(true);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-auto-d11") {independent_auto_buffer_test(false);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-release-tail") {independent_release_tail_test();return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-completed-proof") {independent_completed_tail_test(true);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-completed-control") {independent_completed_tail_test(false);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-grid-d12") {independent_grid_test(true);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-grid-d11") {independent_grid_test(false);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-early-d12") {independent_window_test(true,true);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-early-d11") {independent_window_test(false,true);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-window-d12") {independent_window_test(true);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-window-d11") {independent_window_test(false);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-deadline-d12") {independent_deadline_test(true);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-deadline-d11") {independent_deadline_test(false);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-paced") {independent_paced_wait_test();return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-osr-content") {independent_osr_content_test(true);independent_osr_content_test(false);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-d11-pair-copies") {
        independent_d11_pair_copies_test(false);
        independent_d11_pair_copies_test(true);
        std::puts("Independent D3D11 copy overlap, native release gate and exact FIFO PASS");
        return 0;
    }
    if(argc>1 && std::string_view(argv[1])=="independent") {independent_contract_test(true);independent_contract_test(false);return 0;}
    if(argc>1 && std::string_view(argv[1])=="independent-queued") {independent_fixture_mode=true;queued_d11_publication_test(false);queued_d11_publication_test(true);return 0;}
    if(argc>1 && std::string_view(argv[1])=="queued-publication") {
        queued_d11_publication_test(false);queued_d11_publication_test(true);return 0;
    }
    if(argc>1 && std::string_view(argv[1])=="aer-optical-handoff") {
        for(bool d12:{true,false})for(bool paced:{true,false})aer_optical_handoff_test(d12,paced);
        return 0;
    }
    if(const auto r=rife_aer_handoff_test(argc,argv);r>=0)return r;if(argc>1 && std::string_view(argv[1])=="rife-handoff"){rife_handoff_matrix();return 0;}if(argc>1 && std::string_view(argv[1])=="held-aer"){held_aer_virtual_cycles(true);held_aer_virtual_cycles(false);return 0;}if(argc>1 && std::string_view(argv[1])=="clean-bypass"){independent_clean_admission_test(true);independent_clean_admission_test(false);independent_clean_subcap_admission_test(true);independent_clean_subcap_admission_test(false);independent_clean_source_test(true);independent_clean_source_test(false);stale_native_clock(true,true,true);stale_native_clock(false,true,true);clean_bypass_roundtrip(true);clean_bypass_roundtrip(false);clean_bypass_admission(true);clean_bypass_admission(false);clean_bypass_admission(true,true);clean_bypass_admission(false,true);clean_bypass_admission(true,false,true);clean_bypass_admission(true,true,true);return 0;}if(argc>1 && std::string_view(argv[1])=="ui-destroy"){optional_overlay_destroy(true);optional_overlay_destroy(false);return 0;}
if(argc>1 && std::string_view(argv[1])=="content-refusal"){content_refusal_paths();return 0;}
if(argc>1 && std::string_view(argv[1])=="begin-renewal"){
    for(bool native:{false,true})for(bool director_only:{false,true}) {
        if(!native && director_only)continue;
        native_contract_fixture_mode=native;native_director_only_fixture_mode=director_only;
        for(bool d12:{true,false})for(bool directed:{true,false})for(bool fast:{false,true})
            begin_delayed_renewal(d12,directed,fast);
    }
    return 0;
}
if(argc>1 && std::string_view(argv[1])=="stalled-renewal"){
    for(bool d12:{true,false})for(bool directed:{true,false})stalled_native_renewal(d12,directed,0);
    for(bool directed:{true,false})for(int pattern:{1,2})stalled_native_renewal(true,directed,pattern);
    return 0;
}
if(argc>1 && std::string_view(argv[1])=="stalled-renewal-native"){
    native_contract_fixture_mode=true;stalled_native_renewal(true,true,0);stalled_native_renewal(false,true,0);
    native_director_only_fixture_mode=true;stalled_native_renewal(true,true,0);stalled_native_renewal(false,true,0);
    return 0;
}
if(argc>1 && std::string_view(argv[1])=="rife-ready-clock"){
    for(bool d12:{false,true})for(bool directed:{false,true})for(std::size_t capacity:{2u,3u})rife_ready_clock_checks(d12,directed,capacity);
    return 0;
}

if(argc>1 && std::string_view(argv[1])=="director-native-buffer"){native_contract_fixture_mode=true;native_director_only_fixture_mode=true;native_adaptive_wait_fixture_mode=false;adaptive_buffer_test(true,true);adaptive_buffer_test(true,false);return 0;}
if(argc>1 && std::string_view(argv[1])=="director-buffer-capacity"){director_buffer_capacity_checks(false);director_buffer_capacity_checks(true);return 0;}
if(argc>1 && std::string_view(argv[1])=="director-normal-capacity"){director_normal_capacity_checks(false);director_normal_capacity_checks(true);return 0;}
if(argc>1 && std::string_view(argv[1])=="director-scope-pairs"){director_scope_and_pair_checks(false);director_scope_and_pair_checks(true);return 0;}
if(argc>1 && std::string_view(argv[1])=="director-qualified"){native_director_only_fixture_mode=true;native_refresh_policy_checks();native_adaptive_transitions(false);native_adaptive_transitions(true);return 0;}
if(argc>1 && std::string_view(argv[1])=="director-aged-cycle"){director_aged_cycle_checks(false);director_aged_cycle_checks(true);return 0;}
if(argc>1 && std::string_view(argv[1])=="director-aged-cycle-control"){director_aged_cycle_checks(false,false);return 0;}
if(argc>1 && std::string_view(argv[1])=="native-contract"){native_contract_reference_checks();return 0;}
if(argc>1 && std::string_view(argv[1])=="native-adaptive-wait"){native_refresh_policy_checks();native_adaptive_transitions(false);native_adaptive_transitions(true);return 0;}
if(argc>1 && std::string_view(argv[1])=="native-controls"){native_controls(false);native_controls(true);return 0;}
if(argc>1 && std::string_view(argv[1])=="native-nondraining-controls"){native_nondraining_controls(false);native_nondraining_controls(true);return 0;}
if(argc>1 && std::string_view(argv[1])=="buffer-release-early"){for(bool d:{false,true}){for(bool enabled:{false,true})for(bool alias:{false,true})buffer_release_before_begin(d,enabled,alias);buffer_early_release_cancel(d,false);buffer_early_release_cancel(d,true);}return 0;}if(argc>1 && std::string_view(argv[1])=="buffer-cold-quiet"){buffer_cold_start_logging_off(false);buffer_cold_start_logging_off(true);return 0;}if(argc>1 && std::string_view(argv[1])=="buffer-metadata"){buffer_early_metadata(true);buffer_early_metadata(false);return 0;}if(argc>1 && (std::string_view(argv[1])=="buffer-framework" || std::string_view(argv[1])=="buffer-director")){const bool d=std::string_view(argv[1])=="buffer-director";adaptive_buffer_test(d,true);adaptive_buffer_test(d,false);return 0;}if(argc>1 && std::string_view(argv[1])=="bypass-expired"){stale_native_clock(true,false);stale_native_clock(false,false);return 0;}std::setvbuf(stdout,nullptr,_IONBF,0);if(argc>1){if(std::string_view(argv[1])=="vram-hdr"){vram_hdr_publication_tests();return 0;}if(std::string_view(argv[1])=="owned-d11-alias"){owned_d11_output_alias_tests();return 0;}if(std::string_view(argv[1])=="independent-early-stop-d12" || std::string_view(argv[1])=="independent-early-stop-d11"){independent_early_release_test(std::string_view(argv[1]).ends_with("d12"),true);return 0;}if(std::string_view(argv[1])=="independent-early-release-d12" || std::string_view(argv[1])=="independent-early-release-d11"){independent_early_release_test(std::string_view(argv[1]).ends_with("d12"));return 0;}if(std::string_view(argv[1])=="independent-ready-queue"){independent_ready_queue_learning_test();return 0;}if(std::string_view(argv[1])=="owned-completed"){owned_d11_output_case(true,true);owned_d11_output_case(false,true);return 0;}if(std::string_view(argv[1])=="owned-d11"){owned_d11_output_tests();return 0;}if(std::string_view(argv[1])=="vram"){vram_publication_tests();return 0;}if(std::string_view(argv[1])=="bypass"){fixture_gpu_completion_proof();live_framework_bypass(true);live_framework_bypass(false);bypass_policy_drain();}else if(std::string_view(argv[1])=="metrics"){native_delivery_receipts(true);native_delivery_receipts(false);}else if(std::string_view(argv[1])=="pool"){pooled_publication();pooled_publication(true);pooled_publication(false,false);pooled_publication(true,false);}else if(std::string_view(argv[1])=="app-sink-pool"){app_sink_pool_test(true,false,true);app_sink_pool_test(true,true,true);app_sink_pool_test(false,false,true);app_sink_pool_test(false,true,true);app_sink_pool_test(true,true,false);app_sink_pool_test(false,true,false);native_single_mip_passthrough_test(true,false);native_single_mip_passthrough_test(false,false);native_single_mip_passthrough_test(true,true);native_single_mip_passthrough_test(false,true);}else if(std::string_view(argv[1])=="luke"){luke_acquire_ahead(true);luke_acquire_ahead(false);acquired_capacity(true);acquired_capacity(false);}else if(std::string_view(argv[1])=="advance"){native_end_advance(true);native_end_advance(false);}else if(std::string_view(argv[1])=="source"){copied_source_reuse(true);copied_source_reuse(false);}else if(std::string_view(argv[1])=="clock"){stale_native_clock(true);stale_native_clock(false);native_renewal_failure();nonrenderable_native_clock();bounded_native_window(true);bounded_native_window(false);quiet_native_clock(true);quiet_native_clock(false);}else if(std::string_view(argv[1])=="phase"){physical_clock_pipeline(true);physical_clock_pipeline(false);late_physical_clock();}else if(std::string_view(argv[1])=="margin"){native_margin_scope(true);native_margin_scope(false);}else if(std::string_view(argv[1])=="pipeline"){overlapped_native_wait(false);overlapped_native_wait(true);overlapped_wait_failure();}else if(std::string_view(argv[1])=="fresh"){fresh_runtime_window(true);fresh_runtime_window(false);fresh_runtime_window(true,5);fresh_runtime_window(false,5);}else{cadence_precision(true);cadence_precision(false);}return 0;}stale_native_clock(true);stale_native_clock(false);native_renewal_failure();nonrenderable_native_clock();bounded_native_window(true);bounded_native_window(false);queue_priority_policy();ownership(true);ownership(false);stop_wakeup();failure_wakeup();pending_gpu();preparation_overlap(true);preparation_overlap(false);future_work_dependency(false);future_work_dependency(true);cadence_precision(true);cadence_precision(false);preparation_independence(true);preparation_independence(false);stalled_preparer();unchanged_overlay();same_chain_lookahead(true);same_chain_lookahead(false);changing_overlay_lookahead();stop_prepared_target();reused_real_index(false);reused_real_index(true);static_image_repeat();stop_first_static_target();overlapped_native_wait(false);overlapped_native_wait(true);overlapped_wait_failure();physical_clock_pipeline(true);physical_clock_pipeline(false);late_physical_clock();native_margin_scope(true);native_margin_scope(false);rising_native_wait();fresh_runtime_window(true);fresh_runtime_window(false);fresh_runtime_window(true,5);fresh_runtime_window(false,5);adaptive_source_refill(true);adaptive_source_refill(false);adaptive_source_refill(true,2);adaptive_source_refill(false,2);quiet_native_clock(true);quiet_native_clock(false);copied_source_reuse(true);copied_source_reuse(false);native_end_advance(true);native_end_advance(false);luke_acquire_ahead(true);luke_acquire_ahead(false);acquired_capacity(true);acquired_capacity(false);return 0;}
