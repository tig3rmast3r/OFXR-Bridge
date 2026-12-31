// Actual D3D12 lists, blocked queues and resource destruction. The test reports
// only submissions it has really executed, matching the shipping ingress hook.
#include "xrfg/dlss_motion_vectors.hpp"
#include "xrfg/d3d11_dlss_guides.hpp"
#include <Windows.h>
#include <d3d12sdklayers.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>
#include <cstdlib>
#include <new>

#ifndef XRFG_SNAPSHOT_LIFETIME_FIXTURE_ONLY
// Deterministic failure of receipt bookkeeping, without adding test switches
// to production code. No graphics/API allocation is intercepted across DLLs.
static std::atomic_bool fail_next_snapshot_test_allocation{};
void* operator new(std::size_t bytes) {
    if(fail_next_snapshot_test_allocation.exchange(false,std::memory_order_acq_rel))throw std::bad_alloc();
    if(auto* memory=std::malloc(bytes?bytes:1))return memory;
    throw std::bad_alloc();
}
void* operator new[](std::size_t bytes){return ::operator new(bytes);}
void operator delete(void* memory) noexcept{std::free(memory);}
void operator delete[](void* memory) noexcept{::operator delete(memory);}
void operator delete(void* memory,std::size_t) noexcept{::operator delete(memory);}
void operator delete[](void* memory,std::size_t) noexcept{::operator delete(memory);}
#endif

namespace dlss_snapshot_lifetime_fixture {
using Microsoft::WRL::ComPtr;
void require(bool value,const char* message){if(!value)throw std::runtime_error(message);}
void ok(HRESULT value,const char* message){if(FAILED(value)){std::fprintf(stderr,"HRESULT=%08x\n",unsigned(value));throw std::runtime_error(message);}}
constexpr GUID lifetime_id{0x8a19ca43,0xc1a3,0x4d57,{0x84,0x0a,0xc4,0x54,0x57,0x40,0x86,0xa7}};
struct Counts {std::atomic_uint live{};std::atomic_uint64_t bytes{};};
struct Lifetime final : IUnknown {
    std::atomic<ULONG> references{1};std::shared_ptr<Counts> counts;UINT64 bytes{};
    Lifetime(std::shared_ptr<Counts> value,UINT64 size):counts(std::move(value)),bytes(size){++counts->live;counts->bytes+=bytes;}
    ~Lifetime(){--counts->live;counts->bytes-=bytes;}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id,void** output) override {
        if(!output)return E_POINTER;*output=nullptr;if(id!=__uuidof(IUnknown))return E_NOINTERFACE;
        *output=static_cast<IUnknown*>(this);AddRef();return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override{return ++references;}
    ULONG STDMETHODCALLTYPE Release() override{const auto remaining=--references;if(!remaining)delete this;return remaining;}
};
struct Recording {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    std::shared_ptr<const xrfg::DlssMotionVectorFrame> frame;
};
class SignalFailureQueue final : public ID3D12CommandQueue {
    ComPtr<ID3D12CommandQueue> actual_;std::atomic<ULONG> references_{1};
public:
    unsigned failed_signals{};
    explicit SignalFailureQueue(ID3D12CommandQueue* queue):actual_(queue){}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id,void** output) override {
        if(!output)return E_POINTER;*output=nullptr;
        if(id!=__uuidof(IUnknown) && id!=__uuidof(ID3D12Object) && id!=__uuidof(ID3D12DeviceChild) &&
            id!=__uuidof(ID3D12Pageable) && id!=__uuidof(ID3D12CommandQueue))return E_NOINTERFACE;
        *output=static_cast<ID3D12CommandQueue*>(this);AddRef();return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override{return ++references_;}
    ULONG STDMETHODCALLTYPE Release() override{const auto remaining=--references_;if(!remaining)delete this;return remaining;}
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID g,UINT* s,void* d) override{return actual_->GetPrivateData(g,s,d);}
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID g,UINT s,const void* d) override{return actual_->SetPrivateData(g,s,d);}
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID g,const IUnknown* d) override{return actual_->SetPrivateDataInterface(g,d);}
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR n) override{return actual_->SetName(n);}
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID id,void** output) override{return actual_->GetDevice(id,output);}
    void STDMETHODCALLTYPE UpdateTileMappings(ID3D12Resource* r,UINT n,const D3D12_TILED_RESOURCE_COORDINATE* c,
        const D3D12_TILE_REGION_SIZE* s,ID3D12Heap* h,UINT nr,const D3D12_TILE_RANGE_FLAGS* f,
        const UINT* o,const UINT* t,D3D12_TILE_MAPPING_FLAGS flags) override{actual_->UpdateTileMappings(r,n,c,s,h,nr,f,o,t,flags);}
    void STDMETHODCALLTYPE CopyTileMappings(ID3D12Resource* d,const D3D12_TILED_RESOURCE_COORDINATE* dc,
        ID3D12Resource* s,const D3D12_TILED_RESOURCE_COORDINATE* sc,const D3D12_TILE_REGION_SIZE* z,
        D3D12_TILE_MAPPING_FLAGS f) override{actual_->CopyTileMappings(d,dc,s,sc,z,f);}
    void STDMETHODCALLTYPE ExecuteCommandLists(UINT n,ID3D12CommandList* const* lists) override{actual_->ExecuteCommandLists(n,lists);}
    void STDMETHODCALLTYPE SetMarker(UINT m,const void* d,UINT n) override{actual_->SetMarker(m,d,n);}
    void STDMETHODCALLTYPE BeginEvent(UINT m,const void* d,UINT n) override{actual_->BeginEvent(m,d,n);}
    void STDMETHODCALLTYPE EndEvent() override{actual_->EndEvent();}
    HRESULT STDMETHODCALLTYPE Signal(ID3D12Fence*,UINT64) override{++failed_signals;return E_FAIL;}
    HRESULT STDMETHODCALLTYPE Wait(ID3D12Fence* f,UINT64 v) override{return actual_->Wait(f,v);}
    HRESULT STDMETHODCALLTYPE GetTimestampFrequency(UINT64* f) override{return actual_->GetTimestampFrequency(f);}
    HRESULT STDMETHODCALLTYPE GetClockCalibration(UINT64* g,UINT64* c) override{return actual_->GetClockCalibration(g,c);}
    D3D12_COMMAND_QUEUE_DESC STDMETHODCALLTYPE GetDesc() override{return actual_->GetDesc();}
};
struct Fixture {
    ComPtr<ID3D12Device> device;ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> progress;UINT64 serial{};HANDLE event{CreateEventW(nullptr,FALSE,FALSE,nullptr)};
    std::array<ComPtr<ID3D12Resource>,3> inputs;
    explicit Fixture(bool warp) {
        ComPtr<ID3D12Debug> debug;if(SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))debug->EnableDebugLayer();
        ComPtr<IDXGIAdapter> adapter;
        if(warp){ComPtr<IDXGIFactory4> factory;ok(CreateDXGIFactory1(IID_PPV_ARGS(&factory)),"factory");ok(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)),"WARP adapter");}
        ok(D3D12CreateDevice(adapter.Get(),D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&device)),"real D12 device");
        queue=make_queue();ok(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&progress)),"progress fence");
        for(auto& input:inputs) {
            D3D12_RESOURCE_DESC image{};image.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            image.Width=image.Height=64;image.DepthOrArraySize=image.MipLevels=image.SampleDesc.Count=1;
            image.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
            D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
            ok(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&image,
                D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&input)),"actual DLSS source");
        }
    }
    ~Fixture(){CloseHandle(event);}
    ComPtr<ID3D12CommandQueue> make_queue() {
        D3D12_COMMAND_QUEUE_DESC description{};description.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;
        ComPtr<ID3D12CommandQueue> result;ok(device->CreateCommandQueue(&description,IID_PPV_ARGS(&result)),"actual queue");return result;
    }
    ComPtr<ID3D12Fence> make_fence(){ComPtr<ID3D12Fence> result;ok(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&result)),"actual fence");return result;}
    Recording make_recording() {
        Recording recording;ok(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&recording.allocator)),"allocator");
        ok(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,recording.allocator.Get(),nullptr,
            IID_PPV_ARGS(&recording.list)),"actual command list");return recording;
    }
    void observe(ID3D12Resource* resource,const std::shared_ptr<Counts>& counts) {
        require(resource!=nullptr,"snapshot missing");const auto description=resource->GetDesc();
        const auto size=device->GetResourceAllocationInfo(0,1,&description).SizeInBytes;
        auto* observed=new Lifetime(counts,size);const auto result=resource->SetPrivateDataInterface(lifetime_id,observed);observed->Release();
        ok(result,"resource-local destruction observer");
    }
    Recording publish(std::uint64_t stream,const std::shared_ptr<Counts>& counts,bool protected_lifetime=true,
        ID3D12CommandQueue* producer=nullptr,bool close_list=true,bool rdr2_guide=false) {
        auto recording=make_recording();xrfg::DlssMotionVectorPublication publication;
        publication.stream=stream;publication.output=inputs[0].Get();publication.motion_vectors=inputs[1].Get();publication.depth=inputs[2].Get();
        publication.producer_queue=producer?producer:queue.Get();publication.producer_command_list=recording.list.Get();
        publication.output_width=publication.output_height=publication.motion_width=publication.motion_height=64;
        publication.depth_width=publication.depth_height=64;publication.scale_x=publication.scale_y=1;
        publication.resource_state=publication.depth_resource_state=D3D12_RESOURCE_STATE_COMMON;
        publication.frame_time_delta_ms=16.6f;publication.camera_near=.1f;publication.camera_far=100;
        publication.snapshot_output=!rdr2_guide;publication.direct_output_receipt=protected_lifetime && !rdr2_guide;
        publication.protect_snapshot_lifetime=rdr2_guide;
        publication.raw_motion_variable_interval=rdr2_guide;
        recording.frame=xrfg::publish_dlss_motion_vectors(publication);require(bool(recording.frame),"real snapshot publication");
        if(publication.snapshot_output && recording.frame->output)observe(recording.frame->output.Get(),counts);
        observe(recording.frame->motion_vectors.Get(),counts);observe(recording.frame->depth.Get(),counts);
        if(close_list)ok(recording.list->Close(),"published original list close");return recording;
    }
    void submit(Recording& recording,ID3D12CommandQueue* target=nullptr) {
        if(!target)target=queue.Get();ID3D12CommandList* lists[]{recording.list.Get()};
        target->ExecuteCommandLists(1,lists);xrfg::report_dlss_motion_vector_submission(target,1,lists);
    }
    void wait(ID3D12CommandQueue* target=nullptr) {
        if(!target)target=queue.Get();const auto value=++serial;
        ok(target->Signal(progress.Get(),value),"completion signal");ok(progress->SetEventOnCompletion(value,event),"completion event");
        require(WaitForSingleObject(event,10000)==WAIT_OBJECT_0 && progress->GetCompletedValue()!=UINT64_MAX,"actual GPU completion");
    }
    void check_debug() {
        ComPtr<ID3D12InfoQueue> messages;
        if(FAILED(device.As(&messages)))return;
        for(UINT64 index=0;index<messages->GetNumStoredMessagesAllowedByRetrievalFilter();++index) {
            SIZE_T bytes{};messages->GetMessage(index,nullptr,&bytes);std::vector<char> memory(bytes);
            auto* message=reinterpret_cast<D3D12_MESSAGE*>(memory.data());messages->GetMessage(index,message,&bytes);
            if(message->Severity<=D3D12_MESSAGE_SEVERITY_ERROR){std::fprintf(stderr,"D3D12: %s\n",message->pDescription);require(false,"snapshot GPU resource lifetime/state error");}
        }
    }
    ComPtr<ID3D12CommandAllocator> reset(Recording& recording,bool report=true) {
        ComPtr<ID3D12CommandAllocator> allocator;
        ok(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&allocator)),"fresh Reset allocator");
        ok(recording.list->Reset(allocator.Get(),nullptr),"actual original Reset");
        if(report)xrfg::report_dlss_motion_vector_reset(recording.list.Get());
        return allocator; // the old recording allocator may still be in flight
    }
};
struct ReleaseGate {
    Fixture& fixture;ComPtr<ID3D12CommandQueue> queue;ComPtr<ID3D12Fence> gate;
    ~ReleaseGate(){
        if(gate)gate->Signal(1);
        // A failed assertion must not strand the test process on its own gate.
        try{fixture.wait(queue.Get());}catch(...){}
    }
};
void begin_tracking(){xrfg::configure_dlss_motion_vector_tracking(false);xrfg::retire_disabled_dlss_motion_vector_resources();xrfg::configure_dlss_motion_vector_tracking(true);}
void disable(){xrfg::configure_dlss_motion_vector_tracking(false);xrfg::retire_disabled_dlss_motion_vector_resources();}

void rdr2_guide_pool(Fixture& fixture) {
    begin_tracking();
    const auto counts=std::make_shared<Counts>();
    {
        std::vector<std::uint32_t> tokens;
        for (unsigned i=0; i<36; ++i) {
            auto recording=fixture.publish(41010,counts,true,nullptr,true,true);
            tokens.push_back(recording.frame->color_origin_token);
            fixture.submit(recording);
            fixture.wait();
            if (i>=8) {
                const auto delayed=xrfg::resolve_luke_guide_token(tokens[i-6],fixture.queue.Get(),fixture.device.Get());
                require(delayed && delayed->previous_opposite_guide &&
                    delayed->previous_opposite_guide->color_origin_token==tokens[i-7] &&
                    delayed->previous_same_guide && delayed->previous_same_guide->color_origin_token==tokens[i-8],
                    "six-publication delay lost its exact predecessor guides");
            }
        }
        require(counts->live==20,"unconsumed RDR2 lookup grew instead of reusing compatible completed pairs");
        disable();
        require(!counts->live,"unconsumed guide backing survived retirement");
        begin_tracking();
    }
    std::vector<std::uint32_t> tokens;
    std::shared_ptr<const xrfg::DlssMotionVectorFrame> held;
    for(unsigned i=0;i<180;++i) {
        auto recording=fixture.publish(41011,counts,true,nullptr,true,true);
        tokens.push_back(recording.frame->color_origin_token);
        fixture.submit(recording);fixture.wait();
        if(i==14)held=xrfg::resolve_luke_guide_token(tokens[9],fixture.queue.Get(),fixture.device.Get());
        if(i>=16) {
            // The accepted color can arrive four publications behind ingress.
            const auto frame=xrfg::resolve_luke_guide_token(tokens[i-4],fixture.queue.Get(),fixture.device.Get());
            require(frame && frame->previous_opposite_guide,"delayed RDR2 color lost its guides");
            xrfg::retire_consumed_luke_guides(*frame);
        }
    }
    require(held && held->motion_vectors && held->depth,"retiring lookup records lost a pinned guide");
    require(counts->live < 28,"completed RDR2 guide backing did not shrink after the burst");
    held.reset();fixture.wait();disable();
    require(!counts->live,"disabled RDR2 guide pool retained textures");
}

void rdr2_guide_rejection_reuse(Fixture& fixture) {
    begin_tracking();
    constexpr std::uint64_t stream=41012;
    const auto counts=std::make_shared<Counts>();
    std::pair<ID3D12Resource*,ID3D12Resource*> available;
    std::shared_ptr<const xrfg::DlssMotionVectorFrame> held;
    for(unsigned i=0;i<4;++i) {
        auto recording=fixture.publish(stream,counts,true,nullptr,true,true);
        fixture.submit(recording);
        fixture.wait();
        if(i==0)available={recording.frame->motion_vectors.Get(),recording.frame->depth.Get()};
        if(i==3)held=xrfg::resolve_luke_guide_token(recording.frame->color_origin_token,
            fixture.queue.Get(),fixture.device.Get());
    }
    require(held && held->previous_opposite_guide,"old guide pair must resolve before rejection");
    auto unsubmitted=fixture.publish(stream,counts,true,nullptr,true,true);
    const auto writer_motion=unsubmitted.frame->motion_vectors.Get();
    const auto writer_depth=unsubmitted.frame->depth.Get();
    unsubmitted.frame.reset();
    const auto live=counts->live.load();

    xrfg::invalidate_dlss_motion_vector_stream_history(stream);
    require(!xrfg::resolve_luke_guide_token(held->color_origin_token,fixture.queue.Get(),fixture.device.Get()),
        "the rejected epoch still resolves old markers");
    {
        auto resumed=fixture.publish(stream,counts,true,nullptr,true,true);
        const auto& frame=*resumed.frame;
        require(frame.epoch>held->epoch && frame.serial==1 && frame.previous_serial==0 &&
            !frame.previous_opposite_guide && !frame.previous_same_guide,
            "resumed guides joined across a rejected source");
        require(frame.motion_vectors.Get()==available.first && frame.depth.Get()==available.second &&
            counts->live==live,"compatible completed snapshots were allocated again after rejection");
        require(frame.motion_vectors.Get()!=writer_motion && frame.depth.Get()!=writer_depth &&
            frame.motion_vectors.Get()!=held->motion_vectors.Get() && frame.depth.Get()!=held->depth.Get(),
            "reused the unsubmitted writer's snapshots or a consumer-pinned pair");
        fixture.submit(resumed);
        fixture.wait();
    }
    fixture.submit(unsubmitted);
    fixture.wait();
    {
        auto resumed=fixture.publish(stream,counts,true,nullptr,true,true);
        fixture.submit(resumed);
        fixture.wait();
        const auto resolved=xrfg::resolve_luke_guide_token(resumed.frame->color_origin_token,
            fixture.queue.Get(),fixture.device.Get());
        require(resolved && resolved->previous_opposite_guide &&
            resolved->previous_opposite_guide->epoch==resolved->epoch &&
            resolved->previous_opposite_guide->serial==1,
            "new marker failed to join its exact post-rejection guide pair");
    }
    held.reset();
    disable();
    require(!counts->live,"reused snapshot backing outlived capture shutdown");
}

void unsubmitted_and_blocked_writer(Fixture& fixture) {
    begin_tracking();auto counts=std::make_shared<Counts>();auto recording=fixture.publish(41001,counts);
    require(counts->live==3,"three actual owned snapshots");recording.frame.reset();disable();
    require(counts->live==3,"disable destroyed snapshots referenced by an unsubmitted original list");
    auto gate=fixture.make_fence();ok(fixture.queue->Wait(gate.Get(),1),"hold original producer GPU work");
    fixture.submit(recording);ReleaseGate release{fixture,fixture.queue,gate};xrfg::retire_disabled_dlss_motion_vector_resources();
    require(counts->live==3,"retired producer receipt did not protect blocked GPU copies");
    ok(gate->Signal(1),"release original production");fixture.wait();xrfg::retire_disabled_dlss_motion_vector_resources();
    require(!counts->live && !counts->bytes,"completed disabled snapshots did not retire");
    std::puts("Snapshots: unsubmitted and blocked original producer remain alive; actual Execute+completion retires all bytes PASS");
}
void retired_stream_and_reenable(Fixture& fixture) {
    begin_tracking();auto counts=std::make_shared<Counts>();auto recording=fixture.publish(41002,counts);
    recording.frame.reset();xrfg::retire_dlss_motion_vector_stream(41002);
    require(counts->live==3,"retiring a native feature destroyed its recorded copies");
    disable();xrfg::configure_dlss_motion_vector_tracking(true);
    fixture.submit(recording);fixture.wait();xrfg::retire_disabled_dlss_motion_vector_resources();
    require(!counts->live,"retired stream ignored actual Execute after re-enable");disable();
    std::puts("Snapshots: retired feature still observes original Execute across rapid OFF/ON; zero retained bytes PASS");
}
void protected_consumer(Fixture& fixture) {
    begin_tracking();auto counts=std::make_shared<Counts>();auto original=fixture.publish(41003,counts);
    fixture.submit(original);fixture.wait();
    auto motion=original.frame->motion_retention,depth=original.frame->depth_retention;
    require(motion && depth,"native protected publication lacks consumer receipts");
    disable();require(counts->live==3,"CPU-pinned frame lost its snapshot allocations");
    auto consumer=fixture.make_queue();auto gate=fixture.make_fence(),complete=fixture.make_fence();
    auto read=fixture.make_recording();std::vector<ComPtr<ID3D12Resource>> destinations;
    for(auto* source:{original.frame->motion_vectors.Get(),original.frame->depth.Get()}) {
        const auto description=source->GetDesc();D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};UINT64 bytes{};
        fixture.device->GetCopyableFootprints(&description,0,1,0,&footprint,nullptr,nullptr,&bytes);
        D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC buffer{};buffer.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;buffer.Width=bytes;
        buffer.Height=buffer.DepthOrArraySize=buffer.MipLevels=buffer.SampleDesc.Count=1;buffer.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> destination;ok(fixture.device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,
            &buffer,D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&destination)),"actual consumer readback");
        D3D12_RESOURCE_BARRIER barrier{};barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition={source,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,original.frame->resource_state,D3D12_RESOURCE_STATE_COPY_SOURCE};
        read.list->ResourceBarrier(1,&barrier);
        D3D12_TEXTURE_COPY_LOCATION from{};from.pResource=source;from.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION to{};to.pResource=destination.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;to.PlacedFootprint=footprint;
        read.list->CopyTextureRegion(&to,0,0,0,&from,nullptr);std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);read.list->ResourceBarrier(1,&barrier);
        destinations.push_back(std::move(destination));
    }
    ok(read.list->Close(),"consumer close");ok(consumer->Wait(gate.Get(),1),"hold actual consumer");
    motion->begin_gpu_read();depth->begin_gpu_read();ID3D12CommandList* lists[]{read.list.Get()};consumer->ExecuteCommandLists(1,lists);
    ok(consumer->Signal(complete.Get(),1),"actual consumer completion");
    ReleaseGate release{fixture,consumer,gate};
    ok(motion->retire_gpu_read(complete.Get(),1),"motion consumer receipt");ok(depth->retire_gpu_read(complete.Get(),1),"depth consumer receipt");
    original.frame.reset();motion.reset();depth.reset();xrfg::retire_disabled_dlss_motion_vector_resources();
    require(counts->live==2,"OFF did not preserve actual blocked motion/depth reads or retained unused output");
    ok(gate->Signal(1),"release consumer");fixture.wait(consumer.Get());xrfg::retire_disabled_dlss_motion_vector_resources();
    require(!counts->live,"completed consumer kept private snapshot bytes");
    std::puts("Snapshots: CPU pins and actual separate-queue GPU reads protect exact textures; final fence frees every byte PASS");
}
void independent_writer_queues(Fixture& fixture) {
    begin_tracking();auto counts_a=std::make_shared<Counts>(),counts_b=std::make_shared<Counts>();
    auto second=fixture.make_queue();auto gate=fixture.make_fence();ok(fixture.queue->Wait(gate.Get(),1),"hold first writer");
    auto first=fixture.publish(41004,counts_a);fixture.submit(first);first.frame.reset();
    ReleaseGate release{fixture,fixture.queue,gate};
    auto later=fixture.publish(41004,counts_b,false,second.Get());fixture.submit(later,second.Get());fixture.wait(second.Get());later.frame.reset();
    disable();require(counts_a->live==3 && !counts_b->live,"another writer queue's higher fence value retired blocked original copies");
    ok(gate->Signal(1),"release first writer");fixture.wait();xrfg::retire_disabled_dlss_motion_vector_resources();
    require(!counts_a->live,"first writer allocations survived exact completion");
    std::puts("Snapshots: independent writer queues cannot advance each other's completion receipts PASS");
}
void repeated_toggles(Fixture& fixture) {
    for(unsigned cycle=0;cycle<8;++cycle) {
        begin_tracking();auto counts=std::make_shared<Counts>();auto original=fixture.publish(41005,counts,cycle%2==0);
        fixture.submit(original);fixture.wait();original.frame.reset();disable();
        require(!counts->live && !counts->bytes,"repeated ON/OFF retained completed snapshot allocations");
    }
    std::puts("Snapshots: protected and ordinary guide OFF/ON x8 return to zero owned texture bytes PASS");
}
void successful_reset_cancels_unsubmitted(Fixture& fixture) {
    begin_tracking();auto counts=std::make_shared<Counts>();auto recording=fixture.publish(41101,counts);
    recording.frame.reset();disable();require(counts->live==3,"unsubmitted original copies were not pinned");
    auto allocator=fixture.reset(recording);
    xrfg::retire_disabled_dlss_motion_vector_resources();require(!counts->live,"successful Reset did not cancel abandoned original copies");
    ok(recording.list->Close(),"reset original close");
    std::puts("Snapshots: successful original Reset cancels never-executed OFF copies, zero bytes without Execute PASS");
}
void reset_does_not_cancel_executed_writer(Fixture& fixture) {
    begin_tracking();auto counts=std::make_shared<Counts>();auto recording=fixture.publish(41102,counts);
    auto gate=fixture.make_fence();ok(fixture.queue->Wait(gate.Get(),1),"hold executed writer before Reset");
    fixture.submit(recording);ReleaseGate release{fixture,fixture.queue,gate};recording.frame.reset();disable();
    auto allocator=fixture.reset(recording);
    xrfg::retire_disabled_dlss_motion_vector_resources();require(counts->live==3,"Reset canceled already-executed GPU work");
    ok(gate->Signal(1),"release executed writer after Reset");fixture.wait();xrfg::retire_disabled_dlss_motion_vector_resources();
    require(!counts->live,"actual writer fence did not release Reset list's previous GPU allocations");
    ok(recording.list->Close(),"reset in-flight list close");
    std::puts("Snapshots: Reset preserves already-executed blocked GPU copies until exact writer completion PASS");
}
void failed_reset_preserves_recordings(Fixture& fixture) {
    begin_tracking();auto counts=std::make_shared<Counts>();auto recording=fixture.publish(41103,counts,true,nullptr,false);
    recording.frame.reset();disable();fixture.check_debug();
    ComPtr<ID3D12InfoQueue> messages;fixture.device.As(&messages);
    D3D12_MESSAGE_SEVERITY expected[]{D3D12_MESSAGE_SEVERITY_ERROR,D3D12_MESSAGE_SEVERITY_CORRUPTION};
    D3D12_INFO_QUEUE_FILTER filter{};filter.DenyList.NumSeverities=2;filter.DenyList.pSeverityList=expected;
    if(messages)ok(messages->PushStorageFilter(&filter),"expected failed-Reset validation scope");
    // Reset of an OPEN list is a documented failure. The original recorded
    // copies still exist; only a successful Reset may report cancellation.
    const auto result=recording.list->Reset(recording.allocator.Get(),nullptr);
    if(messages)messages->PopStorageFilter();
    if(SUCCEEDED(result))xrfg::report_dlss_motion_vector_reset(recording.list.Get());
    require(FAILED(result),"open command list Reset unexpectedly succeeded");
    xrfg::retire_disabled_dlss_motion_vector_resources();require(counts->live==3,"failed Reset released original recorded snapshots");
    ok(recording.list->Close(),"failed Reset preserves open-list close");auto allocator=fixture.reset(recording);
    require(!counts->live,"later successful Reset did not retire abandoned copies");ok(recording.list->Close(),"later reset close");
    std::puts("Snapshots: original failed Reset retains recordings; later successful Reset alone releases them PASS");
}
void canceled_history_recovers(Fixture& fixture) {
    begin_tracking();auto counts=std::make_shared<Counts>();auto valid=fixture.publish(41104,counts);
    fixture.submit(valid);fixture.wait();const auto valid_publication=valid.frame->publication;
    require(bool(xrfg::resolve_dlss_guide_publication(41104,valid_publication,fixture.queue.Get())),"submitted original guide unavailable");
    auto valid_allocator=fixture.reset(valid);
    require(bool(xrfg::resolve_dlss_guide_publication(41104,valid_publication,fixture.queue.Get())),"Reset invalidated a guide whose copy actually executed");
    ok(valid.list->Close(),"already-executed reset close");valid.frame.reset();
    auto abandoned=fixture.publish(41104,counts);const auto canceled_epoch=abandoned.frame->epoch;
    const auto canceled_publication=abandoned.frame->publication;auto allocator=fixture.reset(abandoned);
    require(!xrfg::resolve_dlss_guide_publication(41104,canceled_publication,fixture.queue.Get()) &&
        !xrfg::resolve_dlss_motion_vectors(fixture.inputs[0].Get(),fixture.queue.Get()),
        "canceled active guide cache remained resolvable");
    abandoned.frame.reset();ok(abandoned.list->Close(),"canceled active list close");
    auto next=fixture.publish(41104,counts);
    require(next.frame->epoch>canceled_epoch && next.frame->serial==1 && next.frame->previous_serial==0,
        "first valid guide after cancellation did not prime a fresh epoch");
    fixture.submit(next);fixture.wait();
    require(bool(xrfg::resolve_dlss_guide_publication(41104,next.frame->publication,fixture.queue.Get())),"valid guide did not recover after canceled history");
    next.frame.reset();disable();require(!counts->live,"canceled/recovered stream retained completed snapshot bytes");
    std::puts("Snapshots: canceled active guides invalidate, executed guides survive Reset, next production primes fresh and recovers PASS");
}
void unknown_writer_is_not_reset_cancellation(Fixture& fixture) {
    begin_tracking();auto counts=std::make_shared<Counts>();ComPtr<SignalFailureQueue> queue;
    queue.Attach(new SignalFailureQueue(fixture.queue.Get()));auto original=fixture.publish(41105,counts,true,queue.Get());
    fixture.submit(original,queue.Get());fixture.wait();
    require(queue->failed_signals==1,"failed completion receipt fixture did not execute original Signal failure");
    original.frame.reset();disable();auto allocator=fixture.reset(original);
    xrfg::retire_disabled_dlss_motion_vector_resources();
    require(counts->live==3,"Reset reclassified executed Signal-failed work as never submitted");
    ok(original.list->Close(),"quarantined reset list close");
    // No manufactured success fence or whole-queue-idle bypass clears this
    // failed proof. The isolated test process owns the quarantine until exit.
    std::puts("Snapshots: actual Execute with failed Signal remains quarantined after successful Reset (3 expected retained textures) PASS");
}
void execute_attempt_protects_reentrant_reset(Fixture& fixture) {
    begin_tracking();auto counts=std::make_shared<Counts>();auto original=fixture.publish(41106,counts);
    const auto publication=original.frame->publication;original.frame.reset();
    auto gate=fixture.make_fence();ok(fixture.queue->Wait(gate.Get(),1),"hold potentially reentrant original Execute");
    ID3D12CommandList* lists[]{original.list.Get()};
    xrfg::begin_dlss_motion_vector_submission(1,lists);
    require(!xrfg::resolve_dlss_guide_publication(41106,publication,fixture.queue.Get()),"pre-Execute quarantine granted a GPU completion receipt");
    fixture.queue->ExecuteCommandLists(1,lists);
    ReleaseGate release{fixture,fixture.queue,gate};
    // Model a wrapped original Execute which resets the list internally after
    // its native submission, before returning to the post-Execute reporter.
    auto allocator=fixture.reset(original);
    require(counts->live==3,"reentrant Reset canceled a started original Execute attempt");
    disable();xrfg::report_dlss_motion_vector_submission(fixture.queue.Get(),1,lists);
    xrfg::retire_disabled_dlss_motion_vector_resources();require(counts->live==3,"post-Execute receipt released blocked original copies");
    ok(gate->Signal(1),"release original attempted submission");fixture.wait();xrfg::retire_disabled_dlss_motion_vector_resources();
    require(!counts->live,"reentrant Reset prevented actual writer-fence retirement");ok(original.list->Close(),"reentrant Reset close");
    std::puts("Snapshots: pre-Execute attempt blocks reentrant Reset cancellation; only original post-Execute completion frees bytes PASS");
}
void abandoned_attempt_rejects_later_receipt(Fixture& fixture) {
    begin_tracking();auto counts=std::make_shared<Counts>();auto original=fixture.publish(41107,counts);
    ID3D12CommandList* lists[]{original.list.Get()};
#ifndef XRFG_SNAPSHOT_LIFETIME_FIXTURE_ONLY
    fail_next_snapshot_test_allocation=true;
#endif
    xrfg::begin_dlss_motion_vector_submission(1,lists);
    // An original Execute exception has no reliable acceptance/completion
    // receipt. Its catch boundary must not leave an active attempt token.
    xrfg::abandon_dlss_motion_vector_submission(1,lists);
#ifndef XRFG_SNAPSHOT_LIFETIME_FIXTURE_ONLY
    const bool no_allocation=fail_next_snapshot_test_allocation.exchange(false);
    require(no_allocation,"begin/abandon submission attempted a CPU heap allocation");
#endif
    original.frame.reset();disable();auto allocator=fixture.reset(original);
    require(counts->live==3,"Reset canceled an unknown original Execute exception");
    ok(original.list->Close(),"later empty reuse close");
    fixture.queue->ExecuteCommandLists(1,lists);
    xrfg::report_dlss_motion_vector_submission(fixture.queue.Get(),1,lists);fixture.wait();
    xrfg::retire_disabled_dlss_motion_vector_resources();
    require(counts->live==3,"later reuse receipt cleared the abandoned original attempt quarantine");
    std::puts("Snapshots: abandoned Execute exception remains quarantined after later same-COM-list Reset/reuse (3 expected retained textures) PASS");
}
void missing_queue_seals_receipt(Fixture& fixture) {
    begin_tracking();auto counts=std::make_shared<Counts>();auto original=fixture.publish(41109,counts);
    ID3D12CommandList* lists[]{original.list.Get()};xrfg::begin_dlss_motion_vector_submission(1,lists);
    fixture.queue->ExecuteCommandLists(1,lists);
    xrfg::report_dlss_motion_vector_submission(nullptr,1,lists,true);fixture.wait();
    original.frame.reset();disable();auto allocator=fixture.reset(original);
    require(counts->live==3,"missing canonical queue left an executed writer Reset-cancelable");
    ok(original.list->Close(),"missing-queue later empty list close");fixture.queue->ExecuteCommandLists(1,lists);
    xrfg::report_dlss_motion_vector_submission(fixture.queue.Get(),1,lists);fixture.wait();
    xrfg::retire_disabled_dlss_motion_vector_resources();
    require(counts->live==3,"later queue receipt consumed stale started marker from unresolved queue");
    std::puts("Snapshots: missing canonical post-Execute queue seals markers; later receipt cannot clear quarantine (3 expected textures) PASS");
}
void unidentified_input_seals_the_whole_attempt(Fixture& fixture) {
    begin_tracking();auto known_counts=std::make_shared<Counts>(),omitted_counts=std::make_shared<Counts>();
    auto known=fixture.publish(41110,known_counts),omitted=fixture.publish(41111,omitted_counts);
    known.frame.reset();omitted.frame.reset();
    // Model an original batch whose second list could not be normalized. The
    // known subset alone cannot establish which copies the full batch used.
    ID3D12CommandList* unidentified[]{nullptr};xrfg::begin_dlss_motion_vector_submission(1,unidentified);
    ID3D12CommandList* normalized_subset[]{known.list.Get()};
    xrfg::begin_dlss_motion_vector_submission(1,normalized_subset);
    fixture.queue->ExecuteCommandLists(1,normalized_subset);
    xrfg::report_dlss_motion_vector_submission(fixture.queue.Get(),1,normalized_subset,true);fixture.wait();disable();
    auto known_allocator=fixture.reset(known),omitted_allocator=fixture.reset(omitted);
    require(known_counts->live==3 && omitted_counts->live==3,"partial normalization left original batch copies Reset-cancelable");
    ok(known.list->Close(),"known quarantined Reset close");ok(omitted.list->Close(),"omitted quarantined Reset close");
    fixture.queue->ExecuteCommandLists(1,normalized_subset);
    xrfg::report_dlss_motion_vector_submission(fixture.queue.Get(),1,normalized_subset);fixture.wait();
    xrfg::retire_disabled_dlss_motion_vector_resources();
    require(known_counts->live==3 && omitted_counts->live==3,"partial later receipt cleared unidentified original-batch quarantine");
    std::puts("Snapshots: one unidentified original list quarantines the whole pending attempt; partial receipts/Reset cannot free copies (6 expected textures) PASS");
}
#ifndef XRFG_SNAPSHOT_LIFETIME_FIXTURE_ONLY
void failed_receipt_allocation_is_quarantined(Fixture& fixture) {
    begin_tracking();auto counts=std::make_shared<Counts>();auto original=fixture.publish(41108,counts);
    ID3D12CommandList* lists[]{original.list.Get()};xrfg::begin_dlss_motion_vector_submission(1,lists);
    fixture.queue->ExecuteCommandLists(1,lists);
    fail_next_snapshot_test_allocation=true;
    xrfg::report_dlss_motion_vector_submission(fixture.queue.Get(),1,lists,true);
    const bool failure_injected=!fail_next_snapshot_test_allocation.exchange(false);
    require(failure_injected,"receipt allocation failpoint was not consumed");
    fixture.wait();original.frame.reset();disable();auto allocator=fixture.reset(original);
    require(counts->live==3,"receipt bad_alloc left original copies cancelable by Reset");
    ok(original.list->Close(),"receipt failure later empty list close");
    fixture.queue->ExecuteCommandLists(1,lists);
    xrfg::report_dlss_motion_vector_submission(fixture.queue.Get(),1,lists);fixture.wait();
    xrfg::retire_disabled_dlss_motion_vector_resources();
    require(counts->live==3,"later receipt consumed stale submission_started after bad_alloc");
    std::puts("Snapshots: deterministic post-Execute bad_alloc seals markers; later Reset/reuse cannot clear quarantine (3 expected textures) PASS");
}
#endif
void peek_identity_cross_queue(Fixture& fixture) {
    begin_tracking();auto counts=std::make_shared<Counts>();
    auto consumer=fixture.make_queue();
    auto first=fixture.publish(41130,counts);
    const auto same_before=xrfg::peek_dlss_motion_vector_identity(fixture.queue.Get(),64,64);
    require(same_before.stream==41130 && same_before.serial==1,"same-queue peek missed published stream");
    const auto cross_unsubmitted=xrfg::peek_dlss_motion_vector_identity(consumer.Get(),64,64);
    require(cross_unsubmitted.stream==0,"cross-queue peek admitted unsubmitted publication without fence");
    fixture.submit(first);
    const auto cross_submitted=xrfg::peek_dlss_motion_vector_identity(consumer.Get(),64,64);
    require(cross_submitted.stream==41130 && cross_submitted.serial==1,"cross-queue peek missed fence-synchronized same-device stream");
    const auto wrong_size=xrfg::peek_dlss_motion_vector_identity(consumer.Get(),32,64);
    require(wrong_size.stream==0,"cross-queue peek ignored output dimensions");
    auto second=fixture.publish(41131,counts);fixture.submit(second);
    const auto newer=xrfg::peek_dlss_motion_vector_identity(consumer.Get(),64,64);
    require(newer.stream==41131 && newer.serial==1,"cross-queue peek did not advance to newest same-device eye stream");
    first.frame.reset();second.frame.reset();fixture.wait();disable();
    require(!counts->live,"peek_identity_cross_queue retained snapshot allocations");
    std::puts("Snapshots: peek_dlss_motion_vector_identity accepts fence-synced same-device queue and rejects unsubmitted/mismatched PASS");
}
void protected_history_pressure(Fixture& fixture) {
    begin_tracking();
    std::vector<std::shared_ptr<const xrfg::DlssMotionVectorFrame>> held;
    for(unsigned n=1;n<=96;++n) {
        auto recording=fixture.make_recording();
        xrfg::DlssMotionVectorPublication p;
        p.stream=41120;p.output=fixture.inputs[0].Get();p.motion_vectors=fixture.inputs[1].Get();
        p.depth=fixture.inputs[2].Get();p.producer_queue=fixture.queue.Get();p.producer_command_list=recording.list.Get();
        p.output_width=p.output_height=p.motion_width=p.motion_height=p.depth_width=p.depth_height=64;
        p.resource_state=p.depth_resource_state=D3D12_RESOURCE_STATE_COMMON;
        p.protect_snapshot_lifetime=true;p.raw_motion_native_span=1;p.raw_motion_native_span_confirmed=true;
        recording.frame=xrfg::publish_dlss_motion_vectors(p);
        require(bool(recording.frame),"protected producer stalled behind an old consumer and its own token history");
        for(const auto& old:held)require(old->motion_vectors!=recording.frame->motion_vectors &&
            old->depth!=recording.frame->depth,"pressure overwrote an externally pinned guide");
        ok(recording.list->Close(),"pressure publication close");fixture.submit(recording);fixture.wait();
        if(n<=3)held.push_back(recording.frame);
    }
    held.clear();disable();fixture.check_debug();
    std::puts("Protected token history: stale consumer pins cannot stall completed ongoing production PASS");
}

class HookedCommandList final : public ID3D12GraphicsCommandList {
    ComPtr<ID3D12GraphicsCommandList> actual_;
    std::atomic<ULONG> references_{1};
    std::function<void(const char*, ID3D12Resource*)> on_call_;
public:
    HookedCommandList(ID3D12GraphicsCommandList* actual, std::function<void(const char*, ID3D12Resource*)> on_call)
        : actual_(actual), on_call_(std::move(on_call)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** output) override {
        if (!output) return E_POINTER;
        *output = nullptr;
        if (id == __uuidof(IUnknown)) return actual_->QueryInterface(id, output);
        if (id == __uuidof(ID3D12Object) || id == __uuidof(ID3D12DeviceChild) ||
            id == __uuidof(ID3D12CommandList) || id == __uuidof(ID3D12GraphicsCommandList)) {
            *output = static_cast<ID3D12GraphicsCommandList*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto remaining = --references_;
        if (!remaining) delete this;
        return remaining;
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID g, UINT* s, void* d) override { return actual_->GetPrivateData(g, s, d); }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID g, UINT s, const void* d) override { return actual_->SetPrivateData(g, s, d); }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID g, const IUnknown* d) override { return actual_->SetPrivateDataInterface(g, d); }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR n) override { return actual_->SetName(n); }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID id, void** output) override { return actual_->GetDevice(id, output); }
    D3D12_COMMAND_LIST_TYPE STDMETHODCALLTYPE GetType() override { return actual_->GetType(); }
    HRESULT STDMETHODCALLTYPE Close() override { return actual_->Close(); }
    HRESULT STDMETHODCALLTYPE Reset(ID3D12CommandAllocator* a, ID3D12PipelineState* p) override { return actual_->Reset(a, p); }
    void STDMETHODCALLTYPE ClearState(ID3D12PipelineState* p) override { actual_->ClearState(p); }
    void STDMETHODCALLTYPE DrawInstanced(UINT a, UINT b, UINT c, UINT d) override { actual_->DrawInstanced(a, b, c, d); }
    void STDMETHODCALLTYPE DrawIndexedInstanced(UINT a, UINT b, UINT c, INT d, UINT e) override { actual_->DrawIndexedInstanced(a, b, c, d, e); }
    void STDMETHODCALLTYPE Dispatch(UINT x, UINT y, UINT z) override { actual_->Dispatch(x, y, z); }
    void STDMETHODCALLTYPE CopyBufferRegion(ID3D12Resource* d, UINT64 doff, ID3D12Resource* s, UINT64 soff, UINT64 bytes) override { actual_->CopyBufferRegion(d, doff, s, soff, bytes); }
    void STDMETHODCALLTYPE CopyTextureRegion(const D3D12_TEXTURE_COPY_LOCATION* d, UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* s, const D3D12_BOX* b) override {
        actual_->CopyTextureRegion(d, x, y, z, s, b);
        if (on_call_) on_call_("CopyTextureRegion", d ? d->pResource : nullptr);
    }
    void STDMETHODCALLTYPE CopyResource(ID3D12Resource* d, ID3D12Resource* s) override {
        actual_->CopyResource(d, s);
        if (on_call_) on_call_("CopyResource", d);
    }
    void STDMETHODCALLTYPE CopyTiles(ID3D12Resource* a, const D3D12_TILED_RESOURCE_COORDINATE* b, const D3D12_TILE_REGION_SIZE* c, ID3D12Resource* d, UINT64 e, D3D12_TILE_COPY_FLAGS f) override { actual_->CopyTiles(a, b, c, d, e, f); }
    void STDMETHODCALLTYPE ResolveSubresource(ID3D12Resource* a, UINT b, ID3D12Resource* c, UINT d, DXGI_FORMAT e) override { actual_->ResolveSubresource(a, b, c, d, e); }
    void STDMETHODCALLTYPE IASetPrimitiveTopology(D3D12_PRIMITIVE_TOPOLOGY t) override { actual_->IASetPrimitiveTopology(t); }
    void STDMETHODCALLTYPE RSSetViewports(UINT n, const D3D12_VIEWPORT* v) override { actual_->RSSetViewports(n, v); }
    void STDMETHODCALLTYPE RSSetScissorRects(UINT n, const D3D12_RECT* r) override { actual_->RSSetScissorRects(n, r); }
    void STDMETHODCALLTYPE OMSetBlendFactor(const FLOAT f[4]) override { actual_->OMSetBlendFactor(f); }
    void STDMETHODCALLTYPE OMSetStencilRef(UINT r) override { actual_->OMSetStencilRef(r); }
    void STDMETHODCALLTYPE SetPipelineState(ID3D12PipelineState* p) override { actual_->SetPipelineState(p); }
    void STDMETHODCALLTYPE ResourceBarrier(UINT n, const D3D12_RESOURCE_BARRIER* b) override {
        if (on_call_) on_call_("ResourceBarrier", nullptr);
        actual_->ResourceBarrier(n, b);
    }
    void STDMETHODCALLTYPE ExecuteBundle(ID3D12GraphicsCommandList* b) override { actual_->ExecuteBundle(b); }
    void STDMETHODCALLTYPE SetDescriptorHeaps(UINT n, ID3D12DescriptorHeap* const* h) override { actual_->SetDescriptorHeaps(n, h); }
    void STDMETHODCALLTYPE SetComputeRootSignature(ID3D12RootSignature* r) override { actual_->SetComputeRootSignature(r); }
    void STDMETHODCALLTYPE SetGraphicsRootSignature(ID3D12RootSignature* r) override { actual_->SetGraphicsRootSignature(r); }
    void STDMETHODCALLTYPE SetComputeRootDescriptorTable(UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) override { actual_->SetComputeRootDescriptorTable(i, h); }
    void STDMETHODCALLTYPE SetGraphicsRootDescriptorTable(UINT i, D3D12_GPU_DESCRIPTOR_HANDLE h) override { actual_->SetGraphicsRootDescriptorTable(i, h); }
    void STDMETHODCALLTYPE SetComputeRoot32BitConstant(UINT i, UINT v, UINT o) override { actual_->SetComputeRoot32BitConstant(i, v, o); }
    void STDMETHODCALLTYPE SetGraphicsRoot32BitConstant(UINT i, UINT v, UINT o) override { actual_->SetGraphicsRoot32BitConstant(i, v, o); }
    void STDMETHODCALLTYPE SetComputeRoot32BitConstants(UINT i, UINT n, const void* d, UINT o) override { actual_->SetComputeRoot32BitConstants(i, n, d, o); }
    void STDMETHODCALLTYPE SetGraphicsRoot32BitConstants(UINT i, UINT n, const void* d, UINT o) override { actual_->SetGraphicsRoot32BitConstants(i, n, d, o); }
    void STDMETHODCALLTYPE SetComputeRootConstantBufferView(UINT i, D3D12_GPU_VIRTUAL_ADDRESS a) override { actual_->SetComputeRootConstantBufferView(i, a); }
    void STDMETHODCALLTYPE SetGraphicsRootConstantBufferView(UINT i, D3D12_GPU_VIRTUAL_ADDRESS a) override { actual_->SetGraphicsRootConstantBufferView(i, a); }
    void STDMETHODCALLTYPE SetComputeRootShaderResourceView(UINT i, D3D12_GPU_VIRTUAL_ADDRESS a) override { actual_->SetComputeRootShaderResourceView(i, a); }
    void STDMETHODCALLTYPE SetGraphicsRootShaderResourceView(UINT i, D3D12_GPU_VIRTUAL_ADDRESS a) override { actual_->SetGraphicsRootShaderResourceView(i, a); }
    void STDMETHODCALLTYPE SetComputeRootUnorderedAccessView(UINT i, D3D12_GPU_VIRTUAL_ADDRESS a) override { actual_->SetComputeRootUnorderedAccessView(i, a); }
    void STDMETHODCALLTYPE SetGraphicsRootUnorderedAccessView(UINT i, D3D12_GPU_VIRTUAL_ADDRESS a) override { actual_->SetGraphicsRootUnorderedAccessView(i, a); }
    void STDMETHODCALLTYPE IASetIndexBuffer(const D3D12_INDEX_BUFFER_VIEW* v) override { actual_->IASetIndexBuffer(v); }
    void STDMETHODCALLTYPE IASetVertexBuffers(UINT s, UINT n, const D3D12_VERTEX_BUFFER_VIEW* v) override { actual_->IASetVertexBuffers(s, n, v); }
    void STDMETHODCALLTYPE SOSetTargets(UINT s, UINT n, const D3D12_STREAM_OUTPUT_BUFFER_VIEW* v) override { actual_->SOSetTargets(s, n, v); }
    void STDMETHODCALLTYPE OMSetRenderTargets(UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* r, BOOL s, const D3D12_CPU_DESCRIPTOR_HANDLE* d) override { actual_->OMSetRenderTargets(n, r, s, d); }
    void STDMETHODCALLTYPE ClearDepthStencilView(D3D12_CPU_DESCRIPTOR_HANDLE d, D3D12_CLEAR_FLAGS f, FLOAT z, UINT8 s, UINT n, const D3D12_RECT* r) override { actual_->ClearDepthStencilView(d, f, z, s, n, r); }
    void STDMETHODCALLTYPE ClearRenderTargetView(D3D12_CPU_DESCRIPTOR_HANDLE r, const FLOAT c[4], UINT n, const D3D12_RECT* rects) override { actual_->ClearRenderTargetView(r, c, n, rects); }
    void STDMETHODCALLTYPE ClearUnorderedAccessViewUint(D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c, ID3D12Resource* r, const UINT v[4], UINT n, const D3D12_RECT* rects) override { actual_->ClearUnorderedAccessViewUint(g, c, r, v, n, rects); }
    void STDMETHODCALLTYPE ClearUnorderedAccessViewFloat(D3D12_GPU_DESCRIPTOR_HANDLE g, D3D12_CPU_DESCRIPTOR_HANDLE c, ID3D12Resource* r, const FLOAT v[4], UINT n, const D3D12_RECT* rects) override { actual_->ClearUnorderedAccessViewFloat(g, c, r, v, n, rects); }
    void STDMETHODCALLTYPE DiscardResource(ID3D12Resource* r, const D3D12_DISCARD_REGION* d) override { actual_->DiscardResource(r, d); }
    void STDMETHODCALLTYPE BeginQuery(ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT i) override { actual_->BeginQuery(h, t, i); }
    void STDMETHODCALLTYPE EndQuery(ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT i) override { actual_->EndQuery(h, t, i); }
    void STDMETHODCALLTYPE ResolveQueryData(ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT s, UINT n, ID3D12Resource* d, UINT64 o) override { actual_->ResolveQueryData(h, t, s, n, d, o); }
    void STDMETHODCALLTYPE SetPredication(ID3D12Resource* b, UINT64 o, D3D12_PREDICATION_OP op) override { actual_->SetPredication(b, o, op); }
    void STDMETHODCALLTYPE SetMarker(UINT m, const void* d, UINT s) override { actual_->SetMarker(m, d, s); }
    void STDMETHODCALLTYPE BeginEvent(UINT m, const void* d, UINT s) override { actual_->BeginEvent(m, d, s); }
    void STDMETHODCALLTYPE EndEvent() override { actual_->EndEvent(); }
    void STDMETHODCALLTYPE ExecuteIndirect(ID3D12CommandSignature* sig, UINT m, ID3D12Resource* a, UINT64 ao, ID3D12Resource* c, UINT64 co) override { actual_->ExecuteIndirect(sig, m, a, ao, c, co); }
};

class FailingCreateDevice final : public ID3D12Device {
    ComPtr<ID3D12Device> actual_;
    std::atomic<ULONG> references_{1};
    std::atomic_uint remaining_successes_;
public:
    FailingCreateDevice(ID3D12Device* actual, unsigned allow_successes)
        : actual_(actual), remaining_successes_(allow_successes) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** output) override {
        if (!output) return E_POINTER;
        *output = nullptr;
        if (id == __uuidof(IUnknown)) return actual_->QueryInterface(id, output);
        if (id == __uuidof(ID3D12Object) || id == __uuidof(ID3D12Device)) {
            *output = static_cast<ID3D12Device*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++references_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto remaining = --references_;
        if (!remaining) delete this;
        return remaining;
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID g, UINT* s, void* d) override { return actual_->GetPrivateData(g, s, d); }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID g, UINT s, const void* d) override { return actual_->SetPrivateData(g, s, d); }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID g, const IUnknown* d) override { return actual_->SetPrivateDataInterface(g, d); }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR n) override { return actual_->SetName(n); }
    UINT STDMETHODCALLTYPE GetNodeCount() override { return actual_->GetNodeCount(); }
    HRESULT STDMETHODCALLTYPE CreateCommandQueue(const D3D12_COMMAND_QUEUE_DESC* d, REFIID i, void** o) override { return actual_->CreateCommandQueue(d, i, o); }
    HRESULT STDMETHODCALLTYPE CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE t, REFIID i, void** o) override { return actual_->CreateCommandAllocator(t, i, o); }
    HRESULT STDMETHODCALLTYPE CreateGraphicsPipelineState(const D3D12_GRAPHICS_PIPELINE_STATE_DESC* d, REFIID i, void** o) override { return actual_->CreateGraphicsPipelineState(d, i, o); }
    HRESULT STDMETHODCALLTYPE CreateComputePipelineState(const D3D12_COMPUTE_PIPELINE_STATE_DESC* d, REFIID i, void** o) override { return actual_->CreateComputePipelineState(d, i, o); }
    HRESULT STDMETHODCALLTYPE CreateCommandList(UINT m, D3D12_COMMAND_LIST_TYPE t, ID3D12CommandAllocator* a, ID3D12PipelineState* p, REFIID i, void** o) override { return actual_->CreateCommandList(m, t, a, p, i, o); }
    HRESULT STDMETHODCALLTYPE CheckFeatureSupport(D3D12_FEATURE f, void* d, UINT s) override { return actual_->CheckFeatureSupport(f, d, s); }
    HRESULT STDMETHODCALLTYPE CreateDescriptorHeap(const D3D12_DESCRIPTOR_HEAP_DESC* d, REFIID i, void** o) override { return actual_->CreateDescriptorHeap(d, i, o); }
    UINT STDMETHODCALLTYPE GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE t) override { return actual_->GetDescriptorHandleIncrementSize(t); }
    HRESULT STDMETHODCALLTYPE CreateRootSignature(UINT m, const void* b, SIZE_T s, REFIID i, void** o) override { return actual_->CreateRootSignature(m, b, s, i, o); }
    void STDMETHODCALLTYPE CreateConstantBufferView(const D3D12_CONSTANT_BUFFER_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) override { actual_->CreateConstantBufferView(d, h); }
    void STDMETHODCALLTYPE CreateShaderResourceView(ID3D12Resource* r, const D3D12_SHADER_RESOURCE_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) override { actual_->CreateShaderResourceView(r, d, h); }
    void STDMETHODCALLTYPE CreateUnorderedAccessView(ID3D12Resource* r, ID3D12Resource* c, const D3D12_UNORDERED_ACCESS_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) override { actual_->CreateUnorderedAccessView(r, c, d, h); }
    void STDMETHODCALLTYPE CreateRenderTargetView(ID3D12Resource* r, const D3D12_RENDER_TARGET_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) override { actual_->CreateRenderTargetView(r, d, h); }
    void STDMETHODCALLTYPE CreateDepthStencilView(ID3D12Resource* r, const D3D12_DEPTH_STENCIL_VIEW_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) override { actual_->CreateDepthStencilView(r, d, h); }
    void STDMETHODCALLTYPE CreateSampler(const D3D12_SAMPLER_DESC* d, D3D12_CPU_DESCRIPTOR_HANDLE h) override { actual_->CreateSampler(d, h); }
    void STDMETHODCALLTYPE CopyDescriptors(UINT a, const D3D12_CPU_DESCRIPTOR_HANDLE* b, const UINT* c, UINT d, const D3D12_CPU_DESCRIPTOR_HANDLE* e, const UINT* f, D3D12_DESCRIPTOR_HEAP_TYPE t) override { actual_->CopyDescriptors(a, b, c, d, e, f, t); }
    void STDMETHODCALLTYPE CopyDescriptorsSimple(UINT a, D3D12_CPU_DESCRIPTOR_HANDLE b, D3D12_CPU_DESCRIPTOR_HANDLE c, D3D12_DESCRIPTOR_HEAP_TYPE t) override { actual_->CopyDescriptorsSimple(a, b, c, t); }
    D3D12_RESOURCE_ALLOCATION_INFO STDMETHODCALLTYPE GetResourceAllocationInfo(UINT m, UINT n, const D3D12_RESOURCE_DESC* d) override { return actual_->GetResourceAllocationInfo(m, n, d); }
    D3D12_HEAP_PROPERTIES STDMETHODCALLTYPE GetCustomHeapProperties(UINT m, D3D12_HEAP_TYPE t) override { return actual_->GetCustomHeapProperties(m, t); }
    HRESULT STDMETHODCALLTYPE CreateCommittedResource(const D3D12_HEAP_PROPERTIES* h, D3D12_HEAP_FLAGS f, const D3D12_RESOURCE_DESC* d, D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* c, REFIID i, void** o) override {
        unsigned current = remaining_successes_.load(std::memory_order_acquire);
        while (current > 0) {
            if (remaining_successes_.compare_exchange_weak(current, current - 1, std::memory_order_acq_rel)) {
                return actual_->CreateCommittedResource(h, f, d, s, c, i, o);
            }
        }
        return E_OUTOFMEMORY;
    }
    HRESULT STDMETHODCALLTYPE CreateHeap(const D3D12_HEAP_DESC* d, REFIID i, void** o) override { return actual_->CreateHeap(d, i, o); }
    HRESULT STDMETHODCALLTYPE CreatePlacedResource(ID3D12Heap* h, UINT64 off, const D3D12_RESOURCE_DESC* d, D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* c, REFIID i, void** o) override { return actual_->CreatePlacedResource(h, off, d, s, c, i, o); }
    HRESULT STDMETHODCALLTYPE CreateReservedResource(const D3D12_RESOURCE_DESC* d, D3D12_RESOURCE_STATES s, const D3D12_CLEAR_VALUE* c, REFIID i, void** o) override { return actual_->CreateReservedResource(d, s, c, i, o); }
    HRESULT STDMETHODCALLTYPE CreateSharedHandle(ID3D12DeviceChild* o, const SECURITY_ATTRIBUTES* a, DWORD acc, LPCWSTR n, HANDLE* h) override { return actual_->CreateSharedHandle(o, a, acc, n, h); }
    HRESULT STDMETHODCALLTYPE OpenSharedHandle(HANDLE h, REFIID i, void** o) override { return actual_->OpenSharedHandle(h, i, o); }
    HRESULT STDMETHODCALLTYPE OpenSharedHandleByName(LPCWSTR n, DWORD a, HANDLE* h) override { return actual_->OpenSharedHandleByName(n, a, h); }
    HRESULT STDMETHODCALLTYPE MakeResident(UINT n, ID3D12Pageable* const* p) override { return actual_->MakeResident(n, p); }
    HRESULT STDMETHODCALLTYPE Evict(UINT n, ID3D12Pageable* const* p) override { return actual_->Evict(n, p); }
    HRESULT STDMETHODCALLTYPE CreateFence(UINT64 v, D3D12_FENCE_FLAGS f, REFIID i, void** o) override { return actual_->CreateFence(v, f, i, o); }
    HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override { return actual_->GetDeviceRemovedReason(); }
    void STDMETHODCALLTYPE GetCopyableFootprints(const D3D12_RESOURCE_DESC* d, UINT a, UINT b, UINT64 c, D3D12_PLACED_SUBRESOURCE_FOOTPRINT* e, UINT* f, UINT64* g, UINT64* h) override { actual_->GetCopyableFootprints(d, a, b, c, e, f, g, h); }
    HRESULT STDMETHODCALLTYPE CreateQueryHeap(const D3D12_QUERY_HEAP_DESC* d, REFIID i, void** o) override { return actual_->CreateQueryHeap(d, i, o); }
    HRESULT STDMETHODCALLTYPE SetStablePowerState(BOOL e) override { return actual_->SetStablePowerState(e); }
    HRESULT STDMETHODCALLTYPE CreateCommandSignature(const D3D12_COMMAND_SIGNATURE_DESC* d, ID3D12RootSignature* r, REFIID i, void** o) override { return actual_->CreateCommandSignature(d, r, i, o); }
    void STDMETHODCALLTYPE GetResourceTiling(ID3D12Resource* r, UINT* a, D3D12_PACKED_MIP_INFO* b, D3D12_TILE_SHAPE* c, UINT* d, UINT e, D3D12_SUBRESOURCE_TILING* f) override { actual_->GetResourceTiling(r, a, b, c, d, e, f); }
    LUID STDMETHODCALLTYPE GetAdapterLuid() override { return actual_->GetAdapterLuid(); }
};

xrfg::DlssMotionVectorPublication make_basic_publication(
    Fixture& fixture, std::uint64_t stream, ID3D12GraphicsCommandList* list,
    ID3D12Device* verified_device = nullptr) {
    xrfg::DlssMotionVectorPublication p;
    p.stream = stream;
    p.output = fixture.inputs[0].Get();
    p.motion_vectors = fixture.inputs[1].Get();
    p.depth = fixture.inputs[2].Get();
    p.producer_queue = fixture.queue.Get();
    p.producer_command_list = list;
    p.verified_producer_device = verified_device;
    p.output_width = p.output_height = p.motion_width = p.motion_height = 64;
    p.depth_width = p.depth_height = 64;
    p.scale_x = p.scale_y = 1.0f;
    p.resource_state = p.depth_resource_state = D3D12_RESOURCE_STATE_COMMON;
    p.frame_time_delta_ms = 16.6f;
    p.camera_near = 0.1f;
    p.camera_far = 100.0f;
    p.snapshot_output = true;
    p.direct_output_receipt = true;
    return p;
}

void ab_ba_plugin_lock_inversion_no_deadlock(Fixture& fixture) {
    // Reproduces the exact Ace Combat 8 (AC8_VR-Features.bin) AB-BA deadlock:
    // Thread 1 (RHIThread) runs publish_dlss_motion_vectors -> ResourceBarrier/CopyResource -> plugin_mutex.
    // Thread 2 (Presenter) holds plugin_mutex -> ExecuteCommandLists -> begin/report_dlss_motion_vector_submission.
    // Exercises both Frame #1 (g_cancelable_snapshots == 0) and steady-state (pending snapshots > 0).
    for (int phase = 0; phase < 2; ++phase) {
        begin_tracking();
        auto counts = std::make_shared<Counts>();
        Recording prior;
        if (phase == 1) {
            prior = fixture.publish(41200, counts, true, nullptr, true);
        }
        auto recording = fixture.make_recording();
        auto unrelated = fixture.make_recording();
        ok(unrelated.list->Close(), "unrelated presenter list close");
        auto unrelated_queue = fixture.make_queue();

        std::mutex plugin_mutex;
        std::mutex sync_mutex;
        std::condition_variable sync_cv;
        bool entered_cmd_hook = false;
        bool peer_holding_plugin = false;
        bool hook_fired = false;

        ComPtr<HookedCommandList> hooked;
        hooked.Attach(new HookedCommandList(recording.list.Get(), [&](const char* op, ID3D12Resource*) {
            if (std::string_view(op) != "ResourceBarrier" || hook_fired) return;
            hook_fired = true;
            {
                std::unique_lock lk(sync_mutex);
                entered_cmd_hook = true;
                sync_cv.notify_all();
                sync_cv.wait(lk, [&] { return peer_holding_plugin; });
            }
            // Acquire plugin_mutex while inside D3D12 ResourceBarrier (exact AC8_VR-Features pattern).
            std::scoped_lock plugin_lock(plugin_mutex);
        }));

        bool peer_marked = true;
        std::thread presenter([&] {
            std::scoped_lock plugin_lock(plugin_mutex);
            {
                std::unique_lock lk(sync_mutex);
                peer_holding_plugin = true;
                sync_cv.notify_all();
                sync_cv.wait(lk, [&] { return entered_cmd_hook; });
            }
            ID3D12CommandList* lists[]{unrelated.list.Get()};
            peer_marked = xrfg::begin_dlss_motion_vector_submission(1, lists);
            unrelated_queue->ExecuteCommandLists(1, lists);
            xrfg::report_dlss_motion_vector_submission(unrelated_queue.Get(), 1, lists, true);
        });

        auto p = make_basic_publication(fixture, 41201, hooked.Get());
        recording.frame = xrfg::publish_dlss_motion_vectors(p);
        presenter.join();

        require(hook_fired, "AB-BA deadlock test did not enter command-list hook");
        require(!peer_marked, "unrelated presenter list falsely matched DLSS submission");
        require(bool(recording.frame), "publish_dlss_motion_vectors failed under plugin lock contention");
        fixture.observe(recording.frame->output.Get(), counts);
        fixture.observe(recording.frame->motion_vectors.Get(), counts);
        fixture.observe(recording.frame->depth.Get(), counts);
        ok(recording.list->Close(), "AB-BA recording close");
        if (phase == 1) {
            fixture.submit(prior);
            prior.frame.reset();
        }
        fixture.submit(recording);
        fixture.wait();
        fixture.wait(unrelated_queue.Get());
        recording.frame.reset();
        disable();
        require(!counts->live, "AB-BA deadlock test retained snapshot allocations");
    }
    std::puts("Snapshots: AB-BA third-party D3D12 hook lock inversion (Frame #1 and steady-state) completes without deadlock PASS");
}

void disable_during_unlocked_copy_quarantines_recorded_snapshot(Fixture& fixture) {
    begin_tracking();
    auto counts = std::make_shared<Counts>();
    auto recording = fixture.make_recording();

    std::mutex sync_mutex;
    std::condition_variable sync_cv;
    bool copied_first = false;
    bool disabled_done = false;
    unsigned copy_count = 0;

    ComPtr<HookedCommandList> hooked;
    hooked.Attach(new HookedCommandList(recording.list.Get(), [&](const char* op, ID3D12Resource* dst) {
        if (std::string_view(op) != "CopyResource" && std::string_view(op) != "CopyTextureRegion") return;
        fixture.observe(dst, counts);
        if (++copy_count == 1) {
            std::unique_lock lk(sync_mutex);
            copied_first = true;
            sync_cv.notify_all();
            sync_cv.wait(lk, [&] { return disabled_done; });
        }
    }));

    std::thread disabler([&] {
        {
            std::unique_lock lk(sync_mutex);
            sync_cv.wait(lk, [&] { return copied_first; });
        }
        disable();
        {
            std::unique_lock lk(sync_mutex);
            disabled_done = true;
            sync_cv.notify_all();
        }
    });

    auto p = make_basic_publication(fixture, 41202, hooked.Get());
    recording.frame = xrfg::publish_dlss_motion_vectors(p);
    disabler.join();

    require(!recording.frame, "mid-recording disable still published a frame");
    require(copy_count == 3 && counts->live == 3,
        "mid-recording disable destroyed snapshots already referenced by an unsubmitted list");
    ok(recording.list->Close(), "mid-recording disable list close");
    fixture.submit(recording);
    fixture.wait();
    xrfg::retire_disabled_dlss_motion_vector_resources();
    require(!counts->live, "quarantined mid-recording snapshots leaked after GPU completion");
    std::puts("Snapshots: disable mid-recording quarantines already-recorded copies until GPU completion PASS");
}

void partial_copy_failure_quarantines_already_recorded_snapshots(Fixture& fixture) {
    begin_tracking();
    auto counts = std::make_shared<Counts>();
    auto recording = fixture.make_recording();

    // Allow output + motion CreateCommittedResource to succeed, fail depth allocation.
    ComPtr<FailingCreateDevice> failing_device;
    failing_device.Attach(new FailingCreateDevice(fixture.device.Get(), 2));

    unsigned observed_copies = 0;
    ComPtr<HookedCommandList> hooked;
    hooked.Attach(new HookedCommandList(recording.list.Get(), [&](const char* op, ID3D12Resource* dst) {
        if (std::string_view(op) != "CopyResource" && std::string_view(op) != "CopyTextureRegion") return;
        fixture.observe(dst, counts);
        ++observed_copies;
    }));

    auto p = make_basic_publication(fixture, 41203, hooked.Get(), failing_device.Get());
    recording.frame = xrfg::publish_dlss_motion_vectors(p);
    require(!recording.frame, "partial snapshot failure unexpectedly returned a frame");
    require(observed_copies == 2 && counts->live == 2,
        "partial copy failure freed already-recorded output/motion copies before Execute/Reset");
    disable();
    require(counts->live == 2, "disable freed quarantined partial-failure copies before GPU completion");
    ok(recording.list->Close(), "partial-failure list close");
    fixture.submit(recording);
    fixture.wait();
    xrfg::retire_disabled_dlss_motion_vector_resources();
    require(!counts->live, "quarantined partial-failure copies leaked after GPU completion");
    std::puts("Snapshots: partial copy failure quarantines already-recorded copies until GPU completion PASS");
}

void concurrent_publishers_isolate_slots_and_preserve_order(Fixture& fixture) {
    begin_tracking();
    auto counts = std::make_shared<Counts>();
    auto rec_a = fixture.make_recording();
    auto rec_b = fixture.make_recording();
    auto rec_c = fixture.make_recording();

    std::mutex sync_mutex;
    std::condition_variable sync_cv;
    bool paused_a = false;
    bool others_done = false;
    bool paused_once = false;

    ComPtr<HookedCommandList> hooked_a;
    hooked_a.Attach(new HookedCommandList(rec_a.list.Get(), [&](const char* op, ID3D12Resource*) {
        if (std::string_view(op) != "CopyResource" || paused_once) return;
        paused_once = true;
        std::unique_lock lk(sync_mutex);
        paused_a = true;
        sync_cv.notify_all();
        sync_cv.wait(lk, [&] { return others_done; });
    }));

    std::thread publisher_bc([&] {
        {
            std::unique_lock lk(sync_mutex);
            sync_cv.wait(lk, [&] { return paused_a; });
        }
        // Publish concurrently on the SAME stream (41204) and a SECOND stream (41205).
        rec_b.frame = xrfg::publish_dlss_motion_vectors(
            make_basic_publication(fixture, 41204, rec_b.list.Get()));
        rec_c.frame = xrfg::publish_dlss_motion_vectors(
            make_basic_publication(fixture, 41205, rec_c.list.Get()));
        {
            std::unique_lock lk(sync_mutex);
            others_done = true;
            sync_cv.notify_all();
        }
    });

    rec_a.frame = xrfg::publish_dlss_motion_vectors(
        make_basic_publication(fixture, 41204, hooked_a.Get()));
    publisher_bc.join();

    require(rec_a.frame && rec_b.frame && rec_c.frame, "concurrent unlocked publishers failed");
    require(rec_a.frame->motion_vectors.Get() != rec_b.frame->motion_vectors.Get() &&
            rec_a.frame->depth.Get() != rec_b.frame->depth.Get() &&
            rec_a.frame->output.Get() != rec_b.frame->output.Get(),
        "concurrent publishers on the same stream collided on the same snapshot slot");
    require(rec_b.frame->publication < rec_c.frame->publication &&
            rec_c.frame->publication < rec_a.frame->publication,
        "concurrent publication order was not strictly monotonic");
    require(rec_b.frame->serial == 1 && rec_a.frame->serial == 2 && rec_c.frame->serial == 1,
        "concurrent stream serial numbers were inconsistent");

    for (auto* rec : {&rec_a, &rec_b, &rec_c}) {
        fixture.observe(rec->frame->output.Get(), counts);
        fixture.observe(rec->frame->motion_vectors.Get(), counts);
        fixture.observe(rec->frame->depth.Get(), counts);
        ok(rec->list->Close(), "concurrent list close");
        fixture.submit(*rec);
        rec->frame.reset();
    }
    fixture.wait();
    disable();
    require(!counts->live, "concurrent publisher test retained snapshot allocations");
    std::puts("Snapshots: concurrent same-stream and multi-stream unlocked publishers isolate slots and preserve monotonic order PASS");
}

void fast_path_submission_preserves_retirement_and_real_fences(Fixture& fixture) {
    begin_tracking();
    auto counts = std::make_shared<Counts>();
    auto consumer = fixture.make_queue();
    auto unrelated = fixture.make_recording();
    ok(unrelated.list->Close(), "unrelated list close");
    ID3D12CommandList* unrelated_lists[]{unrelated.list.Get()};

    // Unrelated list before any snapshots must return false without taking locks.
    require(!xrfg::begin_dlss_motion_vector_submission(1, unrelated_lists),
        "empty begin_dlss_motion_vector_submission returned true");

    auto recording = fixture.publish(41206, counts);
    ID3D12CommandList* dlss_lists[]{recording.list.Get()};
    // Unrelated list while a real DLSS recording is pending must still return false.
    require(!xrfg::begin_dlss_motion_vector_submission(1, unrelated_lists),
        "unrelated list falsely matched pending DLSS recording");
    // Real DLSS list must return true and stamp a cross-queue fence receipt.
    require(xrfg::begin_dlss_motion_vector_submission(1, dlss_lists),
        "real DLSS list was not marked by begin_dlss_motion_vector_submission");
    fixture.queue->ExecuteCommandLists(1, dlss_lists);
    xrfg::report_dlss_motion_vector_submission(fixture.queue.Get(), 1, dlss_lists, true);
    auto resolved = xrfg::resolve_dlss_guide_publication(
        41206, recording.frame->publication, consumer.Get());
    require(bool(resolved) && resolved->producer_fence && resolved->producer_fence_value != 0,
        "real DLSS submission did not stamp a cross-queue fence under fast-path");

    // Disable while GPU work is still pending, then verify an unrelated
    // post-Execute report still drains g_retirement_pending once completed.
    resolved.reset();
    recording.frame.reset();
    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::retire_disabled_dlss_motion_vector_resources();
    fixture.wait();
    xrfg::report_dlss_motion_vector_submission(consumer.Get(), 1, unrelated_lists, true);
    require(!counts->live, "retired fast-path snapshots leaked after completion");
    std::puts("Snapshots: fast-path submission skips unrelated lists while preserving real DLSS fences and retirement PASS");
}

void ordinary_steady_three_slots_and_burst_retirement(Fixture& fixture) {
    begin_tracking();
    const auto counts = std::make_shared<Counts>();
    // 30 steady publications where each frame finishes before reuse:
    // ordinary producers must stay within 3 steady slots (<= 3 motion + 3 depth + <= 4 output),
    // never warming burst slot 3 unnecessarily.
    for (unsigned i = 0; i < 30; ++i) {
        auto rec = fixture.publish(41250, counts, false);
        fixture.submit(rec);
        fixture.wait();
        rec.frame.reset();
    }
    // Motion + depth should use at most 1-3 steady slots (output ring uses up to 4).
    const auto steady_live = counts->live.load();
    require(steady_live <= 6, "ordinary steady publications warmed burst slot 3 unnecessarily");

    // Hold the writer queue behind a fence while submitting 4 frames so slots
    // 0, 1, 2 are genuinely in-flight when frame 4 bursts into overflow slot 3
    // with zero ERROR_BUSY drops.
    auto gate = fixture.make_fence();
    ok(fixture.queue->Wait(gate.Get(), 1), "hold burst writer queue");
    ReleaseGate release{fixture, fixture.queue, gate};
    std::vector<std::shared_ptr<const xrfg::DlssMotionVectorFrame>> held;
    for (unsigned i = 0; i < 4; ++i) {
        auto rec = fixture.publish(41250, counts, false);
        fixture.submit(rec);
        held.push_back(std::move(rec.frame));
    }
    const auto burst_live = counts->live.load();
    require(burst_live > steady_live, "burst of 4 simultaneous frames did not warm overflow slot 3");
    ok(gate->Signal(1), "release burst writer queue");
    fixture.wait();
    held.clear();

    // Publish 125 calm frames (exceeding kGuideOverflowIdlePublications = 120):
    // overflow slot 3's motion + depth textures must retire automatically.
    for (unsigned i = 0; i < 125; ++i) {
        auto rec = fixture.publish(41250, counts, false);
        fixture.submit(rec);
        fixture.wait();
        rec.frame.reset();
    }
    const auto post_retire_live = counts->live.load();
    require(post_retire_live < burst_live, "idle overflow slot 3 did not retire after 120 calm publications");
    disable();
    require(!counts->live, "steady/burst retirement test leaked snapshot textures");
    std::printf("Snapshots: ordinary steady=%zu burst=%zu retired=%zu (3 steady + burst slot 3 retirement) PASS\n",
        steady_live, burst_live, post_retire_live);
}
} // namespace dlss_snapshot_lifetime_fixture
int main(int argc,char** argv) {
    try {
        using namespace dlss_snapshot_lifetime_fixture;
#ifndef XRFG_SNAPSHOT_LIFETIME_FIXTURE_ONLY
        ID3D12CommandList* no_captures[]{nullptr};fail_next_snapshot_test_allocation=true;
        xrfg::begin_dlss_motion_vector_submission(1,no_captures);
        xrfg::abandon_dlss_motion_vector_submission(1,no_captures);
        const bool no_registry_allocation=fail_next_snapshot_test_allocation.exchange(false);
        require(no_registry_allocation,"empty begin/abandon lazily allocated registry storage");
#endif
        std::setvbuf(stdout,nullptr,_IONBF,0);
        const auto mode=argc>1?std::string_view(argv[1]):std::string_view{};
        Fixture fixture(mode=="warp" || mode=="rdr2-pool" || mode=="rdr2-rejection");
        if(mode=="rdr2-pool") {rdr2_guide_pool(fixture);fixture.check_debug();return 0;}
        if(mode=="rdr2-rejection") {rdr2_guide_rejection_reuse(fixture);fixture.check_debug();return 0;}
        if(argc>1 && std::string_view(argv[1])=="history-pressure") {protected_history_pressure(fixture);return 0;}
        unsubmitted_and_blocked_writer(fixture);retired_stream_and_reenable(fixture);protected_consumer(fixture);
        independent_writer_queues(fixture);repeated_toggles(fixture);
        successful_reset_cancels_unsubmitted(fixture);reset_does_not_cancel_executed_writer(fixture);
        failed_reset_preserves_recordings(fixture);canceled_history_recovers(fixture);
        execute_attempt_protects_reentrant_reset(fixture);
        abandoned_attempt_rejects_later_receipt(fixture);
        missing_queue_seals_receipt(fixture);
        unidentified_input_seals_the_whole_attempt(fixture);
#ifndef XRFG_SNAPSHOT_LIFETIME_FIXTURE_ONLY
        failed_receipt_allocation_is_quarantined(fixture);
#endif
        unknown_writer_is_not_reset_cancellation(fixture);
        peek_identity_cross_queue(fixture);
        ab_ba_plugin_lock_inversion_no_deadlock(fixture);
        disable_during_unlocked_copy_quarantines_recorded_snapshot(fixture);
        partial_copy_failure_quarantines_already_recorded_snapshots(fixture);
        concurrent_publishers_isolate_slots_and_preserve_order(fixture);
        fast_path_submission_preserves_retirement_and_real_fences(fixture);
        ordinary_steady_three_slots_and_burst_retirement(fixture);
        fixture.check_debug();return 0;
    }catch(const std::exception& error){std::fprintf(stderr,"DLSS snapshot lifetime FAIL: %s\n",error.what());return 1;}
}
