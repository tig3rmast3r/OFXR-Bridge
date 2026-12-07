#include "xrfg/d3d11_dlss_guides.hpp"
#include "xrfg/d3d11_guide_transport.hpp"
#include <dxgi1_4.h>
#include <iostream>
#include <vector>
#include <array>
#include <cstring>
#include <cmath>
#include <DirectXPackedVector.h>
#include <d3d11sdklayers.h>
#include <d3d12sdklayers.h>
#include "xrfg/d3d12_native_binding.hpp"
#include "d3d12_reported_device_alias.hpp"
#include "luke_stale_queue_fixture.hpp"
using Microsoft::WRL::ComPtr;
namespace {
unsigned checks{},failures{};
void expect(bool value,const char* message) {++checks;if (!value) {++failures;std::cerr<<"FAIL "<<message<<'\n';}}
void require(HRESULT result,const char* message) {expect(SUCCEEDED(result),message);if (FAILED(result)) {std::cerr<<std::hex<<static_cast<unsigned>(result)<<std::dec<<'\n';throw result;}}
ComPtr<ID3D11Texture2D> texture(ID3D11Device* device,DXGI_FORMAT format,unsigned components,float value) {
    std::vector<float> pixels(8*8*components,value);
    std::vector<std::uint16_t> half(8*8*components,DirectX::PackedVector::XMConvertFloatToHalf(value));
    const bool use_half=format==DXGI_FORMAT_R16G16B16A16_FLOAT || format==DXGI_FORMAT_R16G16_FLOAT;
    D3D11_SUBRESOURCE_DATA data{use_half?static_cast<void*>(half.data()):static_cast<void*>(pixels.data()),8*components*(use_half?sizeof(std::uint16_t):sizeof(float)),0};
    D3D11_TEXTURE2D_DESC desc{};desc.Width=desc.Height=8;desc.MipLevels=desc.ArraySize=1;desc.Format=format;desc.SampleDesc.Count=1;
    desc.BindFlags=D3D11_BIND_SHADER_RESOURCE|D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> result;require(device->CreateTexture2D(&desc,&data,result.GetAddressOf()),"source texture");return result;
}
float read11(ID3D11Device* device,ID3D11DeviceContext* context,ID3D11Texture2D* source,unsigned x=0,unsigned y=0) {
    D3D11_TEXTURE2D_DESC desc{};source->GetDesc(&desc);desc.Usage=D3D11_USAGE_STAGING;desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;desc.BindFlags=desc.MiscFlags=0;
    ComPtr<ID3D11Texture2D> staging;require(device->CreateTexture2D(&desc,nullptr,staging.GetAddressOf()),"readback texture");
    context->CopyResource(staging.Get(),source);D3D11_MAPPED_SUBRESOURCE mapped{};require(context->Map(staging.Get(),0,D3D11_MAP_READ,0,&mapped),"D11 GPU readback");
    float value{};
    const auto* pixel=static_cast<const std::byte*>(mapped.pData)+y*mapped.RowPitch+x*(desc.Format==DXGI_FORMAT_R16G16B16A16_FLOAT?8:4);
    if (desc.Format==DXGI_FORMAT_R16G16B16A16_FLOAT || desc.Format==DXGI_FORMAT_R16G16_FLOAT) {std::uint16_t half{};std::memcpy(&half,pixel,sizeof(half));value=DirectX::PackedVector::XMConvertHalfToFloat(half);}
    else std::memcpy(&value,pixel,sizeof(value));
    context->Unmap(staging.Get(),0);return value;
}
float read12(ID3D12Device* device,ID3D12CommandQueue* queue,ID3D12Resource* source,unsigned x,unsigned y) {
    const auto desc=source->GetDesc();D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};UINT64 total{};
    device->GetCopyableFootprints(&desc,0,1,0,&footprint,nullptr,nullptr,&total);
    D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buffer{};buffer.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;buffer.Width=total;buffer.Height=1;
    buffer.DepthOrArraySize=1;buffer.MipLevels=1;buffer.SampleDesc.Count=1;buffer.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> readback;require(device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&buffer,
        D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(readback.GetAddressOf())),"D12 readback buffer");
    ComPtr<ID3D12CommandAllocator> allocator;require(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(allocator.GetAddressOf())),"readback allocator");
    ComPtr<ID3D12GraphicsCommandList> list;require(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,allocator.Get(),nullptr,IID_PPV_ARGS(list.GetAddressOf())),"readback list");
    D3D12_TEXTURE_COPY_LOCATION to{};to.pResource=readback.Get();to.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;to.PlacedFootprint=footprint;
    D3D12_TEXTURE_COPY_LOCATION from{};from.pResource=source;from.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list->CopyTextureRegion(&to,0,0,0,&from,nullptr);require(list->Close(),"readback close");
    ID3D12CommandList* lists[]{list.Get()};queue->ExecuteCommandLists(1,lists);
    ComPtr<ID3D12Fence> fence;require(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(fence.GetAddressOf())),"readback fence");
    require(queue->Signal(fence.Get(),1),"readback signal");
    HANDLE event=CreateEventW(nullptr,FALSE,FALSE,nullptr);require(fence->SetEventOnCompletion(1,event),"readback event");
    WaitForSingleObject(event,5000);CloseHandle(event);
    void* mapped{};require(readback->Map(0,nullptr,&mapped),"readback map");float value{};
    std::memcpy(&value,static_cast<const std::byte*>(mapped)+y*footprint.Footprint.RowPitch+x*sizeof(float),sizeof(value));
    readback->Unmap(0,nullptr);return value;
}
// A packed depth-stencil (0.2 V521: Skyrim's R24G8, Ready or Not's R32G8X24)
// crosses over as its depth plane in R32_FLOAT, while the game still has it
// bound for writing; the game's bindings come back as they were.
void packed_depth(ID3D11Device* d11,ID3D11DeviceContext* context,ID3D12Device* d12,ID3D12CommandQueue* queue,
    DXGI_FORMAT resource_format,DXGI_FORMAT target_format) {
    D3D11_TEXTURE2D_DESC desc{};desc.Width=desc.Height=8;desc.MipLevels=desc.ArraySize=1;desc.Format=resource_format;
    desc.SampleDesc.Count=1;desc.BindFlags=D3D11_BIND_DEPTH_STENCIL|D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> depth;require(d11->CreateTexture2D(&desc,nullptr,depth.GetAddressOf()),"packed depth-stencil");
    D3D11_DEPTH_STENCIL_VIEW_DESC view{};view.Format=target_format;view.ViewDimension=D3D11_DSV_DIMENSION_TEXTURE2D;
    ComPtr<ID3D11DepthStencilView> target;require(d11->CreateDepthStencilView(depth.Get(),&view,target.GetAddressOf()),"game depth target");
    context->ClearDepthStencilView(target.Get(),D3D11_CLEAR_DEPTH|D3D11_CLEAR_STENCIL,.25f,7);
    context->OMSetRenderTargets(0,nullptr,target.Get());
    xrfg::D3D11GuideTransport transport;require(transport.initialize(context,d12,queue),"packed transport");
    require(transport.begin(),"packed recording");
    require(transport.copy(xrfg::D3D11GuideTransport::depth,depth.Get()),"packed depth crosses over");
    auto* shared=transport.resource(xrfg::D3D11GuideTransport::depth);
    expect(shared && shared->GetDesc().Format==DXGI_FORMAT_R32_FLOAT,"depth plane as R32_FLOAT");
    ComPtr<ID3D11DepthStencilView> bound;context->OMGetRenderTargets(0,nullptr,bound.GetAddressOf());
    expect(bound.Get()==target.Get(),"game depth target rebound");
    ComPtr<ID3D11ComputeShader> shader;context->CSGetShader(shader.GetAddressOf(),nullptr,nullptr);
    expect(!shader,"game compute shader restored");
    require(transport.submit(),"packed submission");require(transport.drain(),"packed retirement");
    if(shared) {
        expect(std::abs(read12(d12,queue,shared,0,0)-.25f)<1e-6f,"depth plane value at the corner");
        expect(std::abs(read12(d12,queue,shared,7,5)-.25f)<1e-6f,"depth plane value inside");
    }
    context->OMSetRenderTargets(0,nullptr,nullptr);
}
void submitted_queue_alias(ID3D11Device* game,ID3D11DeviceContext* context,
    ID3D12Device* device,ID3D12CommandQueue* queue) {
    ComPtr<QueueWithReportedDeviceAlias> producer;
    producer.Attach(new QueueWithReportedDeviceAlias(queue,device));
    auto motion=texture(game,DXGI_FORMAT_R16G16_FLOAT,2,0);
    auto color=texture(game,DXGI_FORMAT_R16G16B16A16_FLOAT,4,.25f);
    xrfg::D3D11GuideTransport transport;
    require(transport.initialize(context,device,producer.Get()),"receipt alias transport");
    require(transport.begin(),"receipt alias begin");
    require(transport.copy(xrfg::D3D11GuideTransport::motion,motion.Get()),"receipt alias motion");
    require(transport.copy(xrfg::D3D11GuideTransport::output,color.Get()),"receipt alias output");
    xrfg::DlssMotionVectorPublication p;p.stream=90992;
    p.output=transport.resource(xrfg::D3D11GuideTransport::output);
    p.motion_vectors=transport.resource(xrfg::D3D11GuideTransport::motion);
    p.producer_queue=producer.Get();p.producer_command_list=transport.list();p.verified_producer_device=device;
    p.output_width=p.output_height=p.motion_width=p.motion_height=8;
    p.resource_state=D3D12_RESOURCE_STATE_COMMON;
    xrfg::configure_dlss_motion_vector_tracking(true);
    const auto frame=xrfg::publish_dlss_motion_vectors(p);expect(bool(frame),"receipt alias publication");
    if(!frame)return;
    std::uint32_t reason{};
    expect(!xrfg::resolve_dlss_guide_publication(p.stream,frame->publication,producer.Get(),&reason)&&reason==4,
        "same producer still needs an actual submission fence");
    require(transport.submit(),"receipt alias actual submission and Signal");
    ComPtr<ReportedDeviceAlias> alias;alias.Attach(new ReportedDeviceAlias(device));
    producer->report_device(alias.Get());
    const auto queries=producer->device_queries();
    const auto resolved=xrfg::resolve_dlss_guide_publication(p.stream,frame->publication,producer.Get(),&reason);
    expect(resolved&&resolved->producer_fence_value&&!reason,
        "exact submitted producer resolves despite a changed reported device alias (r4 code 1105)");
    expect(producer->device_queries()==queries,"same submitted queue needs no reported-device requalification");
    D3D12_COMMAND_QUEUE_DESC desc{};ComPtr<ID3D12CommandQueue> other;
    require(device->CreateCommandQueue(&desc,IID_PPV_ARGS(&other)),"receipt foreign queue");
    ComPtr<QueueWithReportedDeviceAlias> foreign;
    foreign.Attach(new QueueWithReportedDeviceAlias(other.Get(),alias.Get()));
    expect(!xrfg::resolve_dlss_guide_publication(p.stream,frame->publication,foreign.Get(),&reason)&&reason==5,
        "another queue retains the exact fence-owner check");
    foreign->report_device(device);
    expect(bool(xrfg::resolve_dlss_guide_publication(p.stream,frame->publication,foreign.Get(),&reason))&&!reason,
        "another verified queue resolves through an actual GPU Wait");
    expect(!xrfg::resolve_dlss_guide_publication(p.stream,frame->publication+1,producer.Get(),&reason)&&reason==3,
        "same queue does not accept an unrelated publication");
    require(transport.drain(),"receipt alias retirement");
    xrfg::retire_dlss_motion_vector_stream(p.stream);
}
void split_device_capture(ID3D11Device* game,ID3D11DeviceContext* context,
    IDXGIAdapter* adapter,ID3D12Device* xr_device,ID3D12CommandQueue* xr_queue) {
    ComPtr<ID3D11Device> xr_source;ComPtr<ID3D11DeviceContext> xr_context;
    require(D3D11CreateDevice(adapter,D3D_DRIVER_TYPE_UNKNOWN,nullptr,0,nullptr,0,
        D3D11_SDK_VERSION,&xr_source,nullptr,&xr_context),"distinct XR submission device");
    xrfg::register_d3d11_guide_owner(90,xr_source.Get(),xr_device,xr_queue);
    ComPtr<ID3D12Device> capture_device;ComPtr<ID3D12CommandQueue> capture_queue;std::uint64_t generation{};
    expect(xrfg::acquire_d3d11_guide_owner(game,&capture_device,&capture_queue,&generation)==
        HRESULT_FROM_WIN32(ERROR_NOT_READY),"Days Gone split-device lookup reproduces ERROR_NOT_READY");
    std::shared_ptr<xrfg::D3D11GuideCaptureOwner> lease,second_lease;
    require(xrfg::create_d3d11_guide_capture_owner(game,lease),"native game owns a separate capture bridge");
    require(xrfg::acquire_d3d11_guide_owner(game,&capture_device,&capture_queue,&generation,&second_lease),
        "a later NGX feature retains an existing standalone capture bridge");
    expect(lease==second_lease,"no ambiguous duplicate registration for one native source");
    require(xrfg::acquire_d3d11_guide_owner(game,capture_device.ReleaseAndGetAddressOf(),
        capture_queue.ReleaseAndGetAddressOf(),&generation),"game lookup now resolves");
    expect(capture_queue.Get()!=xr_queue&&generation,"capture does not steal the unrelated XR queue");
    ComPtr<ID3D12Device> reconstruction_device;ComPtr<ID3D12CommandQueue> reconstruction_queue;
    expect(!xrfg::query_d3d11_luke_camera_context(&reconstruction_device,&reconstruction_queue),
        "creating a capture bridge alone cannot authorize OSR");
    {
        auto depth=texture(game,DXGI_FORMAT_R32_FLOAT,1,.75f);
        auto motion=texture(game,DXGI_FORMAT_R16G16_FLOAT,2,0);
        auto color=texture(game,DXGI_FORMAT_R16G16B16A16_FLOAT,4,.25f);
        xrfg::D3D11GuideTransport transport;
        require(transport.initialize(context,capture_device.Get(),capture_queue.Get()),"native game transport initialization");
        require(transport.begin(),"split-device capture begins");
        require(transport.copy(xrfg::D3D11GuideTransport::depth,depth.Get()),"actual native game guide crosses to its bridge");
        require(transport.copy(xrfg::D3D11GuideTransport::motion,motion.Get()),"exact native motion transport");
        require(transport.copy(xrfg::D3D11GuideTransport::output,color.Get()),"exact native output transport");
        xrfg::DlssMotionVectorPublication publication;
        publication.stream=90990;publication.output=transport.resource(xrfg::D3D11GuideTransport::output);
        publication.motion_vectors=transport.resource(xrfg::D3D11GuideTransport::motion);
        publication.depth=transport.resource(xrfg::D3D11GuideTransport::depth);
        publication.producer_queue=capture_queue.Get();publication.producer_command_list=transport.list();
        publication.verified_producer_device=capture_device.Get();
        publication.output_width=publication.output_height=publication.motion_width=publication.motion_height=
            publication.depth_width=publication.depth_height=8;
        publication.resource_state=publication.depth_resource_state=D3D12_RESOURCE_STATE_COMMON;
        publication.camera_view_to_clip={1,0,0,0,0,1,0,0,0,0,0,1,0,0,10,0};
        publication.camera_clip_to_view={1,0,0,0,0,1,0,0,0,0,0,.1f,0,0,1,0};
        publication.camera_right={1,0,0};publication.camera_up={0,1,0};publication.camera_forward={0,0,1};
        publication.camera_near=10;publication.camera_far=0;publication.camera_fov_vertical=1.5707963f;
        publication.depth_inverted=publication.depth_infinite=true;
        publication.camera_data_valid=publication.camera_matrices_valid=true;
        publication.camera_frame_token=1;publication.camera_frame_token_valid=true;
        publication.source_clock_owner=reinterpret_cast<std::uintptr_t>(game);publication.source_clock_sequence=1;
        publication.protect_snapshot_lifetime=true;
        xrfg::configure_dlss_motion_vector_tracking(true);
        const auto frame=xrfg::publish_dlss_motion_vectors(publication);
        expect(bool(frame),"exact camera guides publish on the observed game capture bridge");
        expect(xrfg::claim_d3d11_guides(game,generation),"claim the exact game source before checking GPU submission");
        expect(!xrfg::admit_d3d11_luke_camera_context(game,generation,frame),"unsubmitted capture cannot authorize OSR");
        require(transport.submit(),"split-device capture submission");require(transport.drain(),"split-device capture retirement");
        expect(!xrfg::admit_d3d11_luke_camera_context(game,generation+1,frame),"foreign capture generation rejected");
        expect(!xrfg::admit_d3d11_luke_camera_context(xr_source.Get(),generation,frame),"unrelated XR source cannot adopt game camera");
        expect(xrfg::admit_d3d11_luke_camera_context(game,generation,frame),"submitted exact-camera capture authorizes reconstruction");
        expect(xrfg::query_d3d11_luke_camera_context(&reconstruction_device,&reconstruction_queue)&&
            reconstruction_device.Get()==capture_device.Get()&&reconstruction_queue.Get()==capture_queue.Get(),
            "OSR initialization receives the verified capture context");
        expect(std::abs(read12(capture_device.Get(),capture_queue.Get(),
            transport.resource(xrfg::D3D11GuideTransport::depth),7,5)-.75f)<1e-6f,"source guide pixels reach the capture bridge");
    }
    lease.reset();
    require(xrfg::acquire_d3d11_guide_owner(game,capture_device.ReleaseAndGetAddressOf(),
        capture_queue.ReleaseAndGetAddressOf(),&generation),"second feature keeps capture alive");
    second_lease.reset();
    reconstruction_device.Reset();reconstruction_queue.Reset();
    expect(!xrfg::query_d3d11_luke_camera_context(&reconstruction_device,&reconstruction_queue),
        "feature teardown retires OSR capture authority");
    xrfg::retire_dlss_motion_vector_stream(90990);
    expect(xrfg::acquire_d3d11_guide_owner(game,capture_device.ReleaseAndGetAddressOf(),
        capture_queue.ReleaseAndGetAddressOf(),&generation)==HRESULT_FROM_WIN32(ERROR_NOT_READY),"last feature retires capture registration");
    require(xrfg::acquire_d3d11_guide_owner(xr_source.Get(),&capture_device,&capture_queue,&generation),"XR registration remains intact");
    expect(capture_queue.Get()==xr_queue,"XR queue identity preserved");
    xrfg::unregister_d3d11_guide_owner(90);
}
class D3D11DeviceAlias : public ID3D11Device {
public:
    explicit D3D11DeviceAlias(ID3D11Device* native) : native_(native) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(ID3D11Device)) {
            *object = static_cast<ID3D11Device*>(this);
            AddRef();
            return S_OK;
        }
        if (iid == __uuidof(IDXGIDevice)) return native_->QueryInterface(iid, object);
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&references_)); }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto left = InterlockedDecrement(&references_);
        if (!left) delete this;
        return static_cast<ULONG>(left);
    }
    HRESULT STDMETHODCALLTYPE CreateBuffer(const D3D11_BUFFER_DESC* d, const D3D11_SUBRESOURCE_DATA* i, ID3D11Buffer** o) override { return native_->CreateBuffer(d, i, o); }
    HRESULT STDMETHODCALLTYPE CreateTexture1D(const D3D11_TEXTURE1D_DESC* d, const D3D11_SUBRESOURCE_DATA* i, ID3D11Texture1D** o) override { return native_->CreateTexture1D(d, i, o); }
    HRESULT STDMETHODCALLTYPE CreateTexture2D(const D3D11_TEXTURE2D_DESC* d, const D3D11_SUBRESOURCE_DATA* i, ID3D11Texture2D** o) override { return native_->CreateTexture2D(d, i, o); }
    HRESULT STDMETHODCALLTYPE CreateTexture3D(const D3D11_TEXTURE3D_DESC* d, const D3D11_SUBRESOURCE_DATA* i, ID3D11Texture3D** o) override { return native_->CreateTexture3D(d, i, o); }
    HRESULT STDMETHODCALLTYPE CreateShaderResourceView(ID3D11Resource* r, const D3D11_SHADER_RESOURCE_VIEW_DESC* d, ID3D11ShaderResourceView** o) override { return native_->CreateShaderResourceView(r, d, o); }
    HRESULT STDMETHODCALLTYPE CreateUnorderedAccessView(ID3D11Resource* r, const D3D11_UNORDERED_ACCESS_VIEW_DESC* d, ID3D11UnorderedAccessView** o) override { return native_->CreateUnorderedAccessView(r, d, o); }
    HRESULT STDMETHODCALLTYPE CreateRenderTargetView(ID3D11Resource* r, const D3D11_RENDER_TARGET_VIEW_DESC* d, ID3D11RenderTargetView** o) override { return native_->CreateRenderTargetView(r, d, o); }
    HRESULT STDMETHODCALLTYPE CreateDepthStencilView(ID3D11Resource* r, const D3D11_DEPTH_STENCIL_VIEW_DESC* d, ID3D11DepthStencilView** o) override { return native_->CreateDepthStencilView(r, d, o); }
    HRESULT STDMETHODCALLTYPE CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC* d, UINT n, const void* b, SIZE_T l, ID3D11InputLayout** o) override { return native_->CreateInputLayout(d, n, b, l, o); }
    HRESULT STDMETHODCALLTYPE CreateVertexShader(const void* b, SIZE_T l, ID3D11ClassLinkage* c, ID3D11VertexShader** o) override { return native_->CreateVertexShader(b, l, c, o); }
    HRESULT STDMETHODCALLTYPE CreateGeometryShader(const void* b, SIZE_T l, ID3D11ClassLinkage* c, ID3D11GeometryShader** o) override { return native_->CreateGeometryShader(b, l, c, o); }
    HRESULT STDMETHODCALLTYPE CreateGeometryShaderWithStreamOutput(const void* b, SIZE_T l, const D3D11_SO_DECLARATION_ENTRY* s, UINT ne, const UINT* st, UINT ns, UINT rs, ID3D11ClassLinkage* c, ID3D11GeometryShader** o) override { return native_->CreateGeometryShaderWithStreamOutput(b, l, s, ne, st, ns, rs, c, o); }
    HRESULT STDMETHODCALLTYPE CreatePixelShader(const void* b, SIZE_T l, ID3D11ClassLinkage* c, ID3D11PixelShader** o) override { return native_->CreatePixelShader(b, l, c, o); }
    HRESULT STDMETHODCALLTYPE CreateHullShader(const void* b, SIZE_T l, ID3D11ClassLinkage* c, ID3D11HullShader** o) override { return native_->CreateHullShader(b, l, c, o); }
    HRESULT STDMETHODCALLTYPE CreateDomainShader(const void* b, SIZE_T l, ID3D11ClassLinkage* c, ID3D11DomainShader** o) override { return native_->CreateDomainShader(b, l, c, o); }
    HRESULT STDMETHODCALLTYPE CreateComputeShader(const void* b, SIZE_T l, ID3D11ClassLinkage* c, ID3D11ComputeShader** o) override { return native_->CreateComputeShader(b, l, c, o); }
    HRESULT STDMETHODCALLTYPE CreateClassLinkage(ID3D11ClassLinkage** o) override { return native_->CreateClassLinkage(o); }
    HRESULT STDMETHODCALLTYPE CreateBlendState(const D3D11_BLEND_DESC* d, ID3D11BlendState** o) override { return native_->CreateBlendState(d, o); }
    HRESULT STDMETHODCALLTYPE CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC* d, ID3D11DepthStencilState** o) override { return native_->CreateDepthStencilState(d, o); }
    HRESULT STDMETHODCALLTYPE CreateRasterizerState(const D3D11_RASTERIZER_DESC* d, ID3D11RasterizerState** o) override { return native_->CreateRasterizerState(d, o); }
    HRESULT STDMETHODCALLTYPE CreateSamplerState(const D3D11_SAMPLER_DESC* d, ID3D11SamplerState** o) override { return native_->CreateSamplerState(d, o); }
    HRESULT STDMETHODCALLTYPE CreateQuery(const D3D11_QUERY_DESC* d, ID3D11Query** o) override { return native_->CreateQuery(d, o); }
    HRESULT STDMETHODCALLTYPE CreatePredicate(const D3D11_QUERY_DESC* d, ID3D11Predicate** o) override { return native_->CreatePredicate(d, o); }
    HRESULT STDMETHODCALLTYPE CreateCounter(const D3D11_COUNTER_DESC* d, ID3D11Counter** o) override { return native_->CreateCounter(d, o); }
    HRESULT STDMETHODCALLTYPE CreateDeferredContext(UINT f, ID3D11DeviceContext** o) override { return native_->CreateDeferredContext(f, o); }
    HRESULT STDMETHODCALLTYPE OpenSharedResource(HANDLE h, REFIID i, void** o) override { return native_->OpenSharedResource(h, i, o); }
    HRESULT STDMETHODCALLTYPE CheckFormatSupport(DXGI_FORMAT f, UINT* o) override { return native_->CheckFormatSupport(f, o); }
    HRESULT STDMETHODCALLTYPE CheckMultisampleQualityLevels(DXGI_FORMAT f, UINT s, UINT* o) override { return native_->CheckMultisampleQualityLevels(f, s, o); }
    void STDMETHODCALLTYPE CheckCounterInfo(D3D11_COUNTER_INFO* o) override { native_->CheckCounterInfo(o); }
    HRESULT STDMETHODCALLTYPE CheckCounter(const D3D11_COUNTER_DESC* d, D3D11_COUNTER_TYPE* t, UINT* a, LPSTR n, UINT* nl, LPSTR u, UINT* ul, LPSTR ds, UINT* dl) override { return native_->CheckCounter(d, t, a, n, nl, u, ul, ds, dl); }
    HRESULT STDMETHODCALLTYPE CheckFeatureSupport(D3D11_FEATURE f, void* d, UINT n) override { return native_->CheckFeatureSupport(f, d, n); }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID g, UINT* s, void* d) override { return native_->GetPrivateData(g, s, d); }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID g, UINT s, const void* d) override { return native_->SetPrivateData(g, s, d); }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID g, const IUnknown* d) override { return native_->SetPrivateDataInterface(g, d); }
    D3D_FEATURE_LEVEL STDMETHODCALLTYPE GetFeatureLevel() override { return native_->GetFeatureLevel(); }
    UINT STDMETHODCALLTYPE GetCreationFlags() override { return native_->GetCreationFlags(); }
    HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override { return native_->GetDeviceRemovedReason(); }
    void STDMETHODCALLTYPE GetImmediateContext(ID3D11DeviceContext** o) override { native_->GetImmediateContext(o); }
    HRESULT STDMETHODCALLTYPE SetExceptionMode(UINT f) override { return native_->SetExceptionMode(f); }
    UINT STDMETHODCALLTYPE GetExceptionMode() override { return native_->GetExceptionMode(); }
private:
    ComPtr<ID3D11Device> native_;
    volatile LONG references_{1};
};
void proxy_device_owner(ID3D11Device* native, IDXGIAdapter* adapter,
    ID3D12Device* d12, ID3D12CommandQueue* queue) {
    ComPtr<D3D11DeviceAlias> proxy;
    proxy.Attach(new D3D11DeviceAlias(native));
    ComPtr<ID3D11Device> other;
    ComPtr<ID3D11DeviceContext> other_ctx;
    require(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
        D3D11_SDK_VERSION, &other, nullptr, &other_ctx), "distinct same-adapter D3D11 device");
    expect(xrfg::same_d3d11_device(native, proxy.Get()), "proxy matches native via COM private-data round trip");
    expect(xrfg::same_d3d11_device(proxy.Get(), native), "symmetric proxy match");
    expect(!xrfg::same_d3d11_device(native, other.Get()), "distinct same-adapter device rejected");
    expect(!xrfg::same_d3d11_device(proxy.Get(), other.Get()), "proxy does not match distinct same-adapter device");

    xrfg::register_d3d11_guide_owner(91, native, d12, queue);
    ComPtr<ID3D12Device> acquired; ComPtr<ID3D12CommandQueue> acquired_queue; std::uint64_t generation{};
    require(xrfg::acquire_d3d11_guide_owner(proxy.Get(), &acquired, &acquired_queue, &generation),
        "proxy device resolves registered native XR owner");
    expect(acquired.Get() == d12 && acquired_queue.Get() == queue && generation,
        "proxy lookup returns exact DX12 bridge owner");
    expect(xrfg::claim_d3d11_guides(proxy.Get(), generation), "proxy claim marks native owner claimed");
    expect(xrfg::d3d11_guides_claimed(native) && xrfg::d3d11_guides_claimed(proxy.Get()),
        "claimed status visible from both native and proxy device");
    std::shared_ptr<xrfg::D3D11GuideCaptureOwner> duplicate_capture;
    expect(xrfg::create_d3d11_guide_capture_owner(proxy.Get(), duplicate_capture) ==
        HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS) && !duplicate_capture,
        "proxy cannot spawn duplicate capture owner for registered native session");
    xrfg::register_d3d11_guide_owner(92, proxy.Get(), d12, queue);
    expect(xrfg::acquire_d3d11_guide_owner(native, acquired.ReleaseAndGetAddressOf(),
        acquired_queue.ReleaseAndGetAddressOf(), &generation) == E_UNEXPECTED,
        "ambiguous native + proxy registration rejected");
    xrfg::unregister_d3d11_guide_owner(91);
    require(xrfg::acquire_d3d11_guide_owner(native, acquired.ReleaseAndGetAddressOf(),
        acquired_queue.ReleaseAndGetAddressOf(), &generation),
        "native device resolves registered proxy XR owner");
    expect(xrfg::acquire_d3d11_guide_owner(other.Get(), acquired.ReleaseAndGetAddressOf(),
        acquired_queue.ReleaseAndGetAddressOf(), &generation) == HRESULT_FROM_WIN32(ERROR_NOT_READY),
        "distinct same-adapter device still fails with ERROR_NOT_READY");
    xrfg::unregister_d3d11_guide_owner(92);
}
}
int main() {
    ComPtr<ID3D12Debug> debug12;
    const bool validation12=SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(debug12.GetAddressOf())));
    if (validation12) debug12->EnableDebugLayer();
    ComPtr<ID3D11Device> d11;ComPtr<ID3D11DeviceContext> context;D3D_FEATURE_LEVEL level{};
    bool validation11=true;
    HRESULT creation=D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,D3D11_CREATE_DEVICE_DEBUG,nullptr,0,D3D11_SDK_VERSION,d11.GetAddressOf(),&level,context.GetAddressOf());
    if (FAILED(creation)) {validation11=false;creation=D3D11CreateDevice(nullptr,D3D_DRIVER_TYPE_HARDWARE,nullptr,0,nullptr,0,D3D11_SDK_VERSION,d11.GetAddressOf(),&level,context.GetAddressOf());}
    if (FAILED(creation)) return 77;
    ComPtr<IDXGIDevice> dxgi;ComPtr<IDXGIAdapter> adapter;ComPtr<ID3D12Device> d12;ComPtr<ID3D12CommandQueue> queue;
    try {
        require(d11.As(&dxgi),"DXGI device");require(dxgi->GetAdapter(adapter.GetAddressOf()),"same adapter");
        require(D3D12CreateDevice(adapter.Get(),D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(d12.GetAddressOf())),"D12 owner");
        D3D12_COMMAND_QUEUE_DESC q{};require(d12->CreateCommandQueue(&q,IID_PPV_ARGS(queue.GetAddressOf())),"owner queue");
        split_device_capture(d11.Get(),context.Get(),adapter.Get(),d12.Get(),queue.Get());
        proxy_device_owner(d11.Get(),adapter.Get(),d12.Get(),queue.Get());
        submitted_queue_alias(d11.Get(),context.Get(),d12.Get(),queue.Get());
        ComPtr<ID3D12Device> acquired;ComPtr<ID3D12CommandQueue> acquired_queue;std::uint64_t generation{};
        expect(FAILED(xrfg::acquire_d3d11_guide_owner(d11.Get(),acquired.GetAddressOf(),acquired_queue.GetAddressOf(),&generation)),"no speculative owner");
        xrfg::register_d3d11_guide_owner(1,d11.Get(),d12.Get(),queue.Get());
        std::shared_ptr<xrfg::D3D11GuideCaptureOwner> unnecessary_capture;
        expect(xrfg::create_d3d11_guide_capture_owner(d11.Get(),unnecessary_capture)==
            HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS)&&!unnecessary_capture,"standalone capture cannot replace an existing XR owner");
        require(xrfg::acquire_d3d11_guide_owner(d11.Get(),acquired.GetAddressOf(),acquired_queue.GetAddressOf(),&generation),"exact owner");
        expect(acquired.Get()==d12.Get() && acquired_queue.Get()==queue.Get() && generation,"actual queue/device returned");
        expect(xrfg::claim_d3d11_guides(d11.Get(),generation),"claim owner");expect(xrfg::d3d11_guides_claimed(d11.Get()),"strict resource resolution active");
        xrfg::register_d3d11_guide_owner(2,d11.Get(),d12.Get(),queue.Get());
        expect(FAILED(xrfg::acquire_d3d11_guide_owner(d11.Get(),acquired.ReleaseAndGetAddressOf(),acquired_queue.ReleaseAndGetAddressOf(),&generation)),"ambiguous sessions rejected");
        xrfg::unregister_d3d11_guide_owner(2);
        require(xrfg::acquire_d3d11_guide_owner(d11.Get(),acquired.GetAddressOf(),acquired_queue.GetAddressOf(),&generation),"owner resumes");
        auto color=texture(d11.Get(),DXGI_FORMAT_R16G16B16A16_FLOAT,4,.25f);
        auto motion=texture(d11.Get(),DXGI_FORMAT_R16G16_FLOAT,2,.5f);
        auto depth=texture(d11.Get(),DXGI_FORMAT_R32_FLOAT,1,.75f);
        auto eye0=texture(d11.Get(),DXGI_FORMAT_R16G16B16A16_FLOAT,4,.125f),eye1=texture(d11.Get(),DXGI_FORMAT_R16G16B16A16_FLOAT,4,.875f);
        auto final0=texture(d11.Get(),DXGI_FORMAT_R16G16B16A16_FLOAT,4,0),final1=texture(d11.Get(),DXGI_FORMAT_R16G16B16A16_FLOAT,4,0);
        std::array<xrfg::D3D11GuideTransport,2> transport;
        for (auto& bridge:transport) require(bridge.initialize(context.Get(),d12.Get(),queue.Get()),"per-stream shared transport");
        xrfg::configure_dlss_motion_vector_tracking(true);
        std::array<std::shared_ptr<const xrfg::DlssMotionVectorFrame>,2> held_first;
        std::array<std::uint64_t,2> previous_epoch{};
        for (unsigned iteration=0;iteration<20;++iteration) {
            // Deliberately reverse submission order on alternating frames.
            for (unsigned order=0;order<2;++order) {
                const unsigned eye=(iteration&1)?1-order:order;auto& bridge=transport[eye];
                require(bridge.begin(),"allocator/fence retirement");
                require(bridge.copy(xrfg::D3D11GuideTransport::color,color.Get()),"color copy");
                require(bridge.copy(xrfg::D3D11GuideTransport::motion,motion.Get()),"motion copy");
                require(bridge.copy(xrfg::D3D11GuideTransport::depth,depth.Get()),"depth copy");
                require(bridge.copy(xrfg::D3D11GuideTransport::output,eye?eye1.Get():eye0.Get()),"completed SR output copy");
                if (iteration==19) {
                    // Stand in for a DX12 model writing the transported color:
                    // validate genuine GPU writes, then DX11 observes the result.
                    D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};heap_desc.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;heap_desc.NumDescriptors=1;
                    ComPtr<ID3D12DescriptorHeap> heap;require(d12->CreateDescriptorHeap(&heap_desc,IID_PPV_ARGS(heap.GetAddressOf())),"model output RTV");
                    auto* result=bridge.resource(xrfg::D3D11GuideTransport::output);
                    const auto rtv=heap->GetCPUDescriptorHandleForHeapStart();d12->CreateRenderTargetView(result,nullptr,rtv);
                    D3D12_RESOURCE_BARRIER barrier{};barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;barrier.Transition.pResource=result;
                    barrier.Transition.Subresource=D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;barrier.Transition.StateBefore=D3D12_RESOURCE_STATE_COMMON;barrier.Transition.StateAfter=D3D12_RESOURCE_STATE_RENDER_TARGET;
                    bridge.list()->ResourceBarrier(1,&barrier);const float model_color[]{.5f,.5f,.5f,.5f};bridge.list()->ClearRenderTargetView(rtv,model_color,0,nullptr);
                    std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);bridge.list()->ResourceBarrier(1,&barrier);
                }
                xrfg::DlssMotionVectorPublication publication{};publication.stream=100+eye;
                publication.output=bridge.resource(xrfg::D3D11GuideTransport::output);publication.motion_vectors=bridge.resource(xrfg::D3D11GuideTransport::motion);
                publication.depth=bridge.resource(xrfg::D3D11GuideTransport::depth);publication.producer_queue=queue.Get();publication.producer_command_list=bridge.list();
                publication.verified_producer_device=d12.Get();publication.direct_output_receipt=true;
                publication.output_width=publication.output_height=publication.motion_width=publication.motion_height=publication.depth_width=publication.depth_height=8;
                if(iteration>=6 && iteration<12)
                    publication.motion_width=publication.motion_height=publication.depth_width=publication.depth_height=4;
                publication.resource_state=publication.depth_resource_state=D3D12_RESOURCE_STATE_COMMON;publication.scale_x=-8;publication.scale_y=8;
                auto frame=xrfg::publish_dlss_motion_vectors(publication);expect(bool(frame),"owned immutable guide snapshot");
                if(frame) {
                    if(iteration==6 || iteration==12)
                        expect(frame->epoch==previous_epoch[eye]+1 && frame->serial==1 && frame->reset && !frame->previous_same_native_camera,
                            "Quality/Performance transition resets native guide history without NGX Reset");
                    previous_epoch[eye]=frame->epoch;
                }
                if (iteration==0) held_first[eye]=frame;
                require(bridge.submit(),"actual submission and fence receipt");
                if (!frame) continue;
                auto* source=eye?eye1.Get():eye0.Get();auto* target=eye?final1.Get():final0.Get();
                xrfg::set_d3d11_guide_receipt(source,{generation,frame->stream,frame->publication,8,8});
                context->CopyResource(target,source);expect(xrfg::propagate_d3d11_guide_receipt(target,source),"complete resource copy carries identity");
                auto resolved=xrfg::resolve_d3d11_dlss_guides(target,queue.Get());
                expect(resolved && resolved->eye_count==1 && resolved->eyes[0]->stream==100+eye,"eye determined by resource, not call order");
                expect(resolved && resolved->eyes[0]->publication==frame->publication && resolved->eyes[0]->producer_fence_value,"exact publication and real fence");
                require(bridge.copy_back(xrfg::D3D11GuideTransport::output,color.Get()),"completed D12-to-D11 copyback");
                require(bridge.drain(),"retire copyback read before shared resource reuse");
                expect(read11(d11.Get(),context.Get(),color.Get())==(iteration==19?.5f:(eye?.875f:.125f)),"actual GPU copyback pixels");
            }
        }
        const auto valid=xrfg::get_d3d11_guide_receipt(final0.Get());
        xrfg::set_d3d11_guide_receipt(final0.Get(),{generation,100,valid.publication-1,8,8});
        expect(!xrfg::resolve_d3d11_dlss_guides(final0.Get(),queue.Get()),"stale publication never resolves latest");
        xrfg::set_d3d11_guide_receipt(final0.Get(),valid);xrfg::retire_dlss_motion_vector_stream(100);
        expect(!xrfg::resolve_d3d11_dlss_guides(final0.Get(),queue.Get()),"retired stream rejected");
        xrfg::clear_d3d11_guide_receipt(final1.Get());expect(!xrfg::resolve_d3d11_dlss_guides(final1.Get(),queue.Get()),"unknown eye cannot borrow other eye");
        xrfg::unregister_d3d11_guide_owner(1);xrfg::register_d3d11_guide_owner(3,d11.Get(),d12.Get(),queue.Get());
        expect(!xrfg::resolve_d3d11_dlss_guides(eye1.Get(),queue.Get()),"old session receipt rejected");
        xrfg::unregister_d3d11_guide_owner(3);xrfg::retire_dlss_motion_vector_stream(101);
        packed_depth(d11.Get(),context.Get(),d12.Get(),queue.Get(),DXGI_FORMAT_R32G8X24_TYPELESS,DXGI_FORMAT_D32_FLOAT_S8X24_UINT);
        packed_depth(d11.Get(),context.Get(),d12.Get(),queue.Get(),DXGI_FORMAT_R24G8_TYPELESS,DXGI_FORMAT_D24_UNORM_S8_UINT);
        // sRGB output cannot carry a typed UAV. Guide capture must still work
        // with its legal RT/shared flags, independently of model composition.
        D3D11_TEXTURE2D_DESC bgra_desc{};bgra_desc.Width=bgra_desc.Height=8;bgra_desc.ArraySize=bgra_desc.MipLevels=1;
        bgra_desc.Format=DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;bgra_desc.SampleDesc.Count=1;bgra_desc.BindFlags=D3D11_BIND_RENDER_TARGET;
        std::array<std::uint32_t,64> bgra_pixels{};bgra_pixels.fill(0xff406080);D3D11_SUBRESOURCE_DATA bgra_data{bgra_pixels.data(),8*sizeof(std::uint32_t),0};
        ComPtr<ID3D11Texture2D> bgra;require(d11->CreateTexture2D(&bgra_desc,&bgra_data,bgra.GetAddressOf()),"BGRA source");
        require(transport[0].begin(),"BGRA transport recording");
        require(transport[0].copy(xrfg::D3D11GuideTransport::output,bgra.Get()),"BGRA shared copy without illegal UAV");
        expect((transport[0].resource(xrfg::D3D11GuideTransport::output)->GetDesc().Flags&D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)==0,"BGRA support controls actual resource flags");
        require(transport[0].submit(),"BGRA submission");require(transport[0].copy_back(xrfg::D3D11GuideTransport::output,bgra.Get()),"BGRA copyback");
        require(transport[0].drain(),"BGRA GPU retirement");
        // Back-to-back pipelined submissions without intermediate CPU drain,
        // exercising ring-buffered allocators, GPU-side done11 wait, and resize drain.
        {
            xrfg::D3D11GuideTransport pipelined;
            require(pipelined.initialize(context.Get(),d12.Get(),queue.Get()),"pipelined transport init");
            auto mv_a=texture(d11.Get(),DXGI_FORMAT_R16G16_FLOAT,2,.25f);
            auto mv_b=texture(d11.Get(),DXGI_FORMAT_R16G16_FLOAT,2,.75f);
            auto dep_a=texture(d11.Get(),DXGI_FORMAT_R32_FLOAT,1,.5f);
            for (unsigned i=0;i<10;++i) {
                require(pipelined.begin(),"pipelined begin without drain");
                require(pipelined.copy(xrfg::D3D11GuideTransport::motion,(i&1)?mv_b.Get():mv_a.Get()),"pipelined motion copy");
                require(pipelined.copy(xrfg::D3D11GuideTransport::depth,dep_a.Get()),"pipelined depth copy");
                require(pipelined.submit(),"pipelined batched submit");
            }
            // Resize while submissions are still in flight must drain safely before replacing backing.
            D3D11_TEXTURE2D_DESC big_desc{};big_desc.Width=16;big_desc.Height=16;big_desc.MipLevels=1;big_desc.ArraySize=1;
            big_desc.Format=DXGI_FORMAT_R16G16_FLOAT;big_desc.SampleDesc.Count=1;big_desc.BindFlags=D3D11_BIND_SHADER_RESOURCE;
            ComPtr<ID3D11Texture2D> mv_big;require(d11->CreateTexture2D(&big_desc,nullptr,mv_big.GetAddressOf()),"pipelined resize texture");
            require(pipelined.begin(),"pipelined begin before resize");
            require(pipelined.copy(xrfg::D3D11GuideTransport::motion,mv_big.Get()),"pipelined resize copy");
            require(pipelined.submit(),"pipelined resize submit");
            require(pipelined.drain(),"pipelined final retirement");
        }
        expect(SUCCEEDED(d12->GetDeviceRemovedReason()),"GPU device remains healthy");
        unsigned validation_errors{};
        ComPtr<ID3D11InfoQueue> info11;if (validation11 && SUCCEEDED(d11.As(&info11))) {
            for (UINT64 i=0;i<info11->GetNumStoredMessages();++i) {SIZE_T size{};info11->GetMessage(i,nullptr,&size);std::vector<std::byte> storage(size);
                auto* message=reinterpret_cast<D3D11_MESSAGE*>(storage.data());info11->GetMessage(i,message,&size);
                if (message->Severity<=D3D11_MESSAGE_SEVERITY_ERROR) {++validation_errors;std::cerr<<message->pDescription<<'\n';}
            }
        }
        ComPtr<ID3D12InfoQueue> info12;if (validation12 && SUCCEEDED(d12.As(&info12))) {
            for (UINT64 i=0;i<info12->GetNumStoredMessages();++i) {SIZE_T size{};info12->GetMessage(i,nullptr,&size);std::vector<std::byte> storage(size);
                auto* message=reinterpret_cast<D3D12_MESSAGE*>(storage.data());info12->GetMessage(i,message,&size);
                if (message->Severity<=D3D12_MESSAGE_SEVERITY_ERROR) {++validation_errors;std::cerr<<message->pDescription<<'\n';}
            }
        }
        std::cout<<"D11 validation="<<validation11<<" D12 validation="<<validation12<<" GPU errors="<<validation_errors<<'\n';
        expect(validation_errors==0,"GPU validation has no errors");
    } catch (...) {++failures;}
    std::cout<<"D3D11 guide GPU checks="<<checks<<" failures="<<failures<<'\n';return failures?1:0;
}
