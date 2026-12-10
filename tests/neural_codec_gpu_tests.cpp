#include "nr_codec.hpp"
#include <dxgi1_6.h>
#include <d3d12sdklayers.h>
#include <array>
#include <cstdio>

using Microsoft::WRL::ComPtr;
namespace {
void demand(HRESULT result) { if(FAILED(result))throw std::runtime_error(std::format("HRESULT {:X}",unsigned(result))); }
void transition(ID3D12GraphicsCommandList* list,ID3D12Resource* resource,
    D3D12_RESOURCE_STATES from,D3D12_RESOURCE_STATES to) {
    D3D12_RESOURCE_BARRIER barrier{};barrier.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition={resource,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,from,to};list->ResourceBarrier(1,&barrier);
}
}
int main()try {
    ComPtr<ID3D12Debug> debug;if(SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))debug->EnableDebugLayer();
    ComPtr<IDXGIFactory4> factory;demand(CreateDXGIFactory1(IID_PPV_ARGS(&factory)));
    ComPtr<IDXGIAdapter> adapter;demand(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)));
    ComPtr<ID3D12Device> device;demand(D3D12CreateDevice(adapter.Get(),D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&device)));
    ComPtr<ID3D12InfoQueue> messages;device.As(&messages);
    D3D12_COMMAND_QUEUE_DESC qdesc{};qdesc.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;demand(device->CreateCommandQueue(&qdesc,IID_PPV_ARGS(&queue)));
    ComPtr<ID3D12CommandAllocator> allocator;demand(device->CreateCommandAllocator(qdesc.Type,IID_PPV_ARGS(&allocator)));
    ComPtr<ID3D12GraphicsCommandList> list;demand(device->CreateCommandList(0,qdesc.Type,allocator.Get(),nullptr,IID_PPV_ARGS(&list)));
    constexpr UINT width=8,height=8;
    D3D12_RESOURCE_DESC texture{};texture.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    texture.Width=width;texture.Height=height;texture.DepthOrArraySize=1;texture.MipLevels=1;
    texture.Format=DXGI_FORMAT_R32G32B32A32_FLOAT;texture.SampleDesc.Count=1;
    texture.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_HEAP_PROPERTIES local{};local.Type=D3D12_HEAP_TYPE_DEFAULT;
    auto create=[&](D3D12_RESOURCE_STATES state){ComPtr<ID3D12Resource> r;
        demand(device->CreateCommittedResource(&local,D3D12_HEAP_FLAG_NONE,&texture,state,nullptr,IID_PPV_ARGS(&r)));return r;};
    auto source=create(D3D12_RESOURCE_STATE_COPY_DEST),encoded=create(D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
        original=create(D3D12_RESOURCE_STATE_UNORDERED_ACCESS),output=create(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};UINT rows{};UINT64 rowbytes{},bytes{};
    device->GetCopyableFootprints(&texture,0,1,0,&footprint,&rows,&rowbytes,&bytes);
    D3D12_RESOURCE_DESC buffer{};buffer.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;buffer.Width=bytes;
    buffer.Height=1;buffer.DepthOrArraySize=1;buffer.MipLevels=1;buffer.SampleDesc.Count=1;
    buffer.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES upload_heap{};upload_heap.Type=D3D12_HEAP_TYPE_UPLOAD;
    D3D12_HEAP_PROPERTIES read_heap{};read_heap.Type=D3D12_HEAP_TYPE_READBACK;
    ComPtr<ID3D12Resource> upload,readback;
    demand(device->CreateCommittedResource(&upload_heap,D3D12_HEAP_FLAG_NONE,&buffer,
        D3D12_RESOURCE_STATE_GENERIC_READ,nullptr,IID_PPV_ARGS(&upload)));
    demand(device->CreateCommittedResource(&read_heap,D3D12_HEAP_FLAG_NONE,&buffer,
        D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&readback)));
    const std::array<float,4> pixel{.125f,.25f,.5f,1.f};void* mapped{};D3D12_RANGE empty{};
    demand(upload->Map(0,&empty,&mapped));
    for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x)
        memcpy(static_cast<char*>(mapped)+footprint.Offset+y*footprint.Footprint.RowPitch+x*sizeof(pixel),pixel.data(),sizeof(pixel));
    upload->Unmap(0,nullptr);
    D3D12_TEXTURE_COPY_LOCATION input{};input.pResource=upload.Get();input.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;input.PlacedFootprint=footprint;
    D3D12_TEXTURE_COPY_LOCATION dest{};dest.pResource=source.Get();dest.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list->CopyTextureRegion(&dest,0,0,0,&input,nullptr);
    transition(list.Get(),source.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    DlssNr_Dx12 codec("standalone NR fixture",device.Get());if(!codec.IsInit())throw std::runtime_error("codec pipeline initialization");
    codec.begin_recording();
    DlssNrConstants params{};params.Mode=DlssNrMode_Encode;params.WhitePoint=1.f;params.Width=width;params.Height=height;
    if(!codec.Dispatch(list.Get(),params,source.Get(),nullptr,nullptr,nullptr,nullptr,encoded.Get(),original.Get()))throw std::runtime_error("encode dispatch");
    transition(list.Get(),encoded.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(list.Get(),original.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    params.Mode=DlssNrMode_Resolve;params.TransferStrength=0.f;params.ColourStrength=1.f;params.MaxRatio=2.f;
    params.GuideWidth=width;params.GuideHeight=height;
    if(!codec.Dispatch(list.Get(),params,encoded.Get(),encoded.Get(),original.Get(),nullptr,nullptr,output.Get(),nullptr))throw std::runtime_error("resolve dispatch");
    transition(list.Get(),output.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
    D3D12_TEXTURE_COPY_LOCATION read{};read.pResource=readback.Get();read.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;read.PlacedFootprint=footprint;
    dest.pResource=output.Get();list->CopyTextureRegion(&read,0,0,0,&dest,nullptr);demand(list->Close());codec.end_recording();
    ID3D12CommandList* submitted[]={list.Get()};queue->ExecuteCommandLists(1,submitted);
    ComPtr<ID3D12Fence> fence;demand(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)));demand(queue->Signal(fence.Get(),1));
    HANDLE event=CreateEventW(nullptr,FALSE,FALSE,nullptr);demand(fence->SetEventOnCompletion(1,event));
    auto waited=WaitForSingleObject(event,10000);CloseHandle(event);if(waited!=WAIT_OBJECT_0)throw std::runtime_error("GPU retirement");
    D3D12_RANGE entire{0,size_t(bytes)};demand(readback->Map(0,&entire,&mapped));unsigned verified{};
    for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x) {
        const auto actual=static_cast<const char*>(mapped)+footprint.Offset+y*footprint.Footprint.RowPitch+x*sizeof(pixel);
        if(memcmp(actual,pixel.data(),sizeof(pixel)))throw std::runtime_error("zero transfer must be bit-identical");++verified;
    }
    readback->Unmap(0,&empty);
    // A second, exactly retired recording changes both source ownership and
    // codec constants. Retained descriptors from the first recording must not
    // redirect the new work or preserve the old resource graph indefinitely.
    demand(allocator->Reset());demand(list->Reset(allocator.Get(),nullptr));
    auto next_source=create(D3D12_RESOURCE_STATE_COPY_DEST);dest.pResource=next_source.Get();
    list->CopyTextureRegion(&dest,0,0,0,&input,nullptr);
    transition(list.Get(),next_source.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(list.Get(),encoded.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    transition(list.Get(),original.Get(),D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    transition(list.Get(),output.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    codec.begin_recording();params.Mode=DlssNrMode_Encode;params.WhitePoint=2.f;
    if(!codec.Dispatch(list.Get(),params,next_source.Get(),nullptr,nullptr,nullptr,nullptr,encoded.Get(),original.Get()))
        throw std::runtime_error("second encode dispatch");
    transition(list.Get(),encoded.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transition(list.Get(),original.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    params.Mode=DlssNrMode_Resolve;
    if(!codec.Dispatch(list.Get(),params,encoded.Get(),encoded.Get(),original.Get(),nullptr,nullptr,output.Get(),nullptr))
        throw std::runtime_error("second resolve dispatch");
    transition(list.Get(),output.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
    dest.pResource=output.Get();list->CopyTextureRegion(&read,0,0,0,&dest,nullptr);demand(list->Close());codec.end_recording();
    queue->ExecuteCommandLists(1,submitted);demand(queue->Signal(fence.Get(),2));
    event=CreateEventW(nullptr,FALSE,FALSE,nullptr);demand(fence->SetEventOnCompletion(2,event));
    waited=WaitForSingleObject(event,10000);CloseHandle(event);if(waited!=WAIT_OBJECT_0)throw std::runtime_error("second GPU retirement");
    demand(readback->Map(0,&entire,&mapped));
    for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x) {
        const auto actual=static_cast<const char*>(mapped)+footprint.Offset+y*footprint.Footprint.RowPitch+x*sizeof(pixel);
        if(memcmp(actual,pixel.data(),sizeof(pixel)))throw std::runtime_error("second recording must be bit-identical");++verified;
    }
    readback->Unmap(0,&empty);
    // Independent offset/extent patterns make swapped guides, filtered motion,
    // scaled values and reading outside the ROI observable on the actual GPU.
    demand(upload->Map(0,&empty,&mapped));
    for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x) {
        const std::array<float,4> value{float(x+10*y),float(100+y)-float(x),0.f,1.f};
        memcpy(static_cast<char*>(mapped)+footprint.Offset+y*footprint.Footprint.RowPitch+x*sizeof(value),value.data(),sizeof(value));
    }
    upload->Unmap(0,nullptr);
    auto patterned=create(D3D12_RESOURCE_STATE_COPY_DEST);
    UINT64 serial=2;
    for(unsigned percent:{100u,75u,50u,25u}) {
        const UINT work=width*percent/100;
        demand(allocator->Reset());demand(list->Reset(allocator.Get(),nullptr));
        if(percent==100) {
            dest.pResource=patterned.Get();list->CopyTextureRegion(&dest,0,0,0,&input,nullptr);
            transition(list.Get(),patterned.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        auto guideDesc=texture;guideDesc.Width=guideDesc.Height=work;
        std::array<ComPtr<ID3D12Resource>,2> guides,reads;
        std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT,2> layouts{};
        std::array<UINT64,2> lengths{};
        for(unsigned i=0;i<2;++i) {
            guideDesc.Format=i?DXGI_FORMAT_R32G32_FLOAT:DXGI_FORMAT_R32_FLOAT;
            demand(device->CreateCommittedResource(&local,D3D12_HEAP_FLAG_NONE,&guideDesc,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS,nullptr,IID_PPV_ARGS(&guides[i])));
            device->GetCopyableFootprints(&guideDesc,0,1,0,&layouts[i],&rows,&rowbytes,&lengths[i]);
            auto rb=buffer;rb.Width=lengths[i];
            demand(device->CreateCommittedResource(&read_heap,D3D12_HEAP_FLAG_NONE,&rb,
                D3D12_RESOURCE_STATE_COPY_DEST,nullptr,IID_PPV_ARGS(&reads[i])));
        }
        codec.begin_recording();DlssNrConstants c{};
        c.Mode=DlssNrMode_ResizePrivateGuides;c.Width=c.Height=work;
        c.DepthX=2;c.DepthY=1;c.DepthWidth=4;c.DepthHeight=6;
        c.MotionX=1;c.MotionY=3;c.MotionWidth=6;c.MotionHeight=4;
        if(!codec.Dispatch(list.Get(),c,patterned.Get(),patterned.Get(),nullptr,nullptr,nullptr,guides[0].Get(),guides[1].Get()))
            throw std::runtime_error("matched guide dispatch");
        for(unsigned i=0;i<2;++i) {
            transition(list.Get(),guides[i].Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION dst{};dst.pResource=reads[i].Get();dst.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;dst.PlacedFootprint=layouts[i];
            D3D12_TEXTURE_COPY_LOCATION src{};src.pResource=guides[i].Get();src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            list->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
        }
        demand(list->Close());codec.end_recording();queue->ExecuteCommandLists(1,submitted);
        demand(queue->Signal(fence.Get(),++serial));
        event=CreateEventW(nullptr,FALSE,FALSE,nullptr);demand(fence->SetEventOnCompletion(serial,event));
        waited=WaitForSingleObject(event,10000);CloseHandle(event);if(waited!=WAIT_OBJECT_0)throw std::runtime_error("guide GPU retirement");
        for(unsigned i=0;i<2;++i) {
            D3D12_RANGE range{0,size_t(lengths[i])};demand(reads[i]->Map(0,&range,&mapped));
            for(UINT y=0;y<work;++y)for(UINT x=0;x<work;++x) {
                const UINT sx=(i?1:2)+UINT((float(x)+.5f)/float(work)*float(i?6:4));
                const UINT sy=(i?3:1)+UINT((float(y)+.5f)/float(work)*float(i?4:6));
                const auto* actual=reinterpret_cast<const float*>(static_cast<const char*>(mapped)+layouts[i].Offset+y*layouts[i].Footprint.RowPitch+x*sizeof(float)*(i?2:1));
                if(actual[0]!=float(sx+10*sy)||(i&&actual[1]!=float(100+sy)-float(sx)))throw std::runtime_error("guide ROI, point sampling or vector units changed");
                ++verified;
            }
            reads[i]->Unmap(0,&empty);
        }
    }
    // Verify Foveated NR elliptical feathering shader: corner = pure original, center = pure resolved.
    {
        auto res_tex = create(D3D12_RESOURCE_STATE_COPY_DEST);
        auto orig_tex = create(D3D12_RESOURCE_STATE_COPY_DEST);
        auto out_tex = create(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        ComPtr<ID3D12Resource> up_res, up_orig, rb_out;
        demand(device->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&up_res)));
        demand(device->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&up_orig)));
        demand(device->CreateCommittedResource(&read_heap, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rb_out)));
        const std::array<float,4> px_res{0.f, 1.f, 0.f, 1.f}, px_orig{1.f, 0.f, 0.f, 1.f};
        demand(up_res->Map(0, &empty, &mapped));
        for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x)
            memcpy(static_cast<char*>(mapped)+footprint.Offset+y*footprint.Footprint.RowPitch+x*sizeof(px_res), px_res.data(), sizeof(px_res));
        up_res->Unmap(0, nullptr);
        demand(up_orig->Map(0, &empty, &mapped));
        for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x)
            memcpy(static_cast<char*>(mapped)+footprint.Offset+y*footprint.Footprint.RowPitch+x*sizeof(px_orig), px_orig.data(), sizeof(px_orig));
        up_orig->Unmap(0, nullptr);

        demand(allocator->Reset());demand(list->Reset(allocator.Get(), nullptr));
        codec.begin_recording();
        D3D12_TEXTURE_COPY_LOCATION s1{up_res.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, footprint};
        D3D12_TEXTURE_COPY_LOCATION d1{res_tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        list->CopyTextureRegion(&d1, 0, 0, 0, &s1, nullptr);
        D3D12_TEXTURE_COPY_LOCATION s2{up_orig.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, footprint};
        D3D12_TEXTURE_COPY_LOCATION d2{orig_tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        list->CopyTextureRegion(&d2, 0, 0, 0, &s2, nullptr);
        transition(list.Get(), res_tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(list.Get(), orig_tex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

        DlssNrConstants fp{};
        fp.Mode = DlssNrMode_FoveatedFeather;
        fp.Width = width;
        fp.Height = height;
        fp.TransferStrength = 0.15f;
        fp.ColourStrength = 0.15f;
        fp.DebugView = 1u; // elliptical
        if(!codec.Dispatch(list.Get(), fp, res_tex.Get(), nullptr, orig_tex.Get(), nullptr, nullptr, out_tex.Get(), nullptr))
            throw std::runtime_error("foveated feather dispatch");
        transition(list.Get(), out_tex.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION rdst{rb_out.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, footprint};
        D3D12_TEXTURE_COPY_LOCATION rsrc{out_tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        list->CopyTextureRegion(&rdst, 0, 0, 0, &rsrc, nullptr);
        demand(list->Close());codec.end_recording();queue->ExecuteCommandLists(1, submitted);
        demand(queue->Signal(fence.Get(), ++serial));
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);demand(fence->SetEventOnCompletion(serial, event));
        waited = WaitForSingleObject(event, 10000);CloseHandle(event);if(waited!=WAIT_OBJECT_0)throw std::runtime_error("feather GPU retirement");

        D3D12_RANGE range{0, size_t(bytes)};demand(rb_out->Map(0, &range, &mapped));
        auto at = [&](UINT x, UINT y) {
            return reinterpret_cast<const float*>(static_cast<const char*>(mapped) + footprint.Offset + y * footprint.Footprint.RowPitch + x * 16);
        };
        const float* corner = at(0, 0);
        const float* center = at(width / 2, height / 2);
        if (corner[0] < 0.99f || corner[1] > 0.01f) throw std::runtime_error("foveated feather corner must match untouched original");
        if (center[1] < 0.99f || center[0] > 0.01f) throw std::runtime_error("foveated feather center must match NR resolved output");
        rb_out->Unmap(0, &empty);
        verified += 2;
    }
    // Verify constant-only ROI changes (simulating foveated gaze movement) reuse the cached
    // descriptor binding via the root-CBV constant ring without creating new heaps/buffers.
    {
        auto guideDesc = texture;
        guideDesc.Width = guideDesc.Height = 4;
        std::array<ComPtr<ID3D12Resource>, 2> guides, reads;
        std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, 2> layouts{};
        std::array<UINT64, 2> lengths{};
        for (unsigned i = 0; i < 2; ++i) {
            guideDesc.Format = i ? DXGI_FORMAT_R32G32_FLOAT : DXGI_FORMAT_R32_FLOAT;
            demand(device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &guideDesc,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&guides[i])));
            device->GetCopyableFootprints(&guideDesc, 0, 1, 0, &layouts[i], &rows, &rowbytes, &lengths[i]);
            auto rb = buffer;
            rb.Width = lengths[i];
            demand(device->CreateCommittedResource(&read_heap, D3D12_HEAP_FLAG_NONE, &rb,
                D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&reads[i])));
        }
        const uint64_t bindingsBefore = codec.bindings_created();
        const std::array<std::pair<UINT, UINT>, 4> shifts{{{0u, 0u}, {1u, 2u}, {3u, 1u}, {2u, 3u}}};
        for (const auto [ox, oy] : shifts) {
            demand(allocator->Reset());
            demand(list->Reset(allocator.Get(), nullptr));
            codec.begin_recording();
            DlssNrConstants c{};
            c.Mode = DlssNrMode_ResizePrivateGuides;
            c.Width = c.Height = 4;
            c.DepthX = ox; c.DepthY = oy; c.DepthWidth = 4; c.DepthHeight = 4;
            c.MotionX = ox; c.MotionY = oy; c.MotionWidth = 4; c.MotionHeight = 4;
            if (!codec.Dispatch(list.Get(), c, patterned.Get(), patterned.Get(), nullptr, nullptr, nullptr, guides[0].Get(), guides[1].Get()))
                throw std::runtime_error("shifted ROI guide dispatch");
            for (unsigned i = 0; i < 2; ++i) {
                transition(list.Get(), guides[i].Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
                D3D12_TEXTURE_COPY_LOCATION dst{reads[i].Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, layouts[i]};
                D3D12_TEXTURE_COPY_LOCATION src{guides[i].Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
                list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                transition(list.Get(), guides[i].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            }
            demand(list->Close());
            codec.end_recording();
            queue->ExecuteCommandLists(1, submitted);
            demand(queue->Signal(fence.Get(), ++serial));
            event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            demand(fence->SetEventOnCompletion(serial, event));
            waited = WaitForSingleObject(event, 10000);
            CloseHandle(event);
            if (waited != WAIT_OBJECT_0) throw std::runtime_error("shifted ROI GPU retirement");
            for (unsigned i = 0; i < 2; ++i) {
                D3D12_RANGE range{0, size_t(lengths[i])};
                demand(reads[i]->Map(0, &range, &mapped));
                const auto* actual = reinterpret_cast<const float*>(static_cast<const char*>(mapped) + layouts[i].Offset);
                if (actual[0] != float(ox + 10 * oy) || (i && actual[1] != float(100 + oy) - float(ox)))
                    throw std::runtime_error("shifted ROI root-CBV constants did not apply");
                reads[i]->Unmap(0, &empty);
                ++verified;
            }
        }
        if (codec.bindings_created() != bindingsBefore + 1)
            throw std::runtime_error("constant-only ROI shifts must reuse the cached descriptor binding");
    }
    // Verify synthetic optical-flow + fallback depth shaders for non-DLSS Post-tonemap NR.
    {
        const UINT sw = 64, sh = 64, fw = 16, fh = 16;
        auto texDesc = texture;
        texDesc.Width = sw; texDesc.Height = sh; texDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        ComPtr<ID3D12Resource> curTex, prevTex, curUp, prevUp, flowTex, depthTex, motionTex, rbDepth, rbMotion;
        demand(device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&curTex)));
        demand(device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &texDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&prevTex)));
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fpColor{};
        UINT64 colorBytes{};
        device->GetCopyableFootprints(&texDesc, 0, 1, 0, &fpColor, &rows, &rowbytes, &colorBytes);
        auto upBuf = buffer; upBuf.Width = colorBytes;
        demand(device->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &upBuf, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&curUp)));
        demand(device->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &upBuf, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&prevUp)));
        auto fillSquare = [&](ID3D12Resource* up, int cx, int cy) {
            demand(up->Map(0, &empty, &mapped));
            for (UINT y = 0; y < sh; ++y) {
                auto* row = reinterpret_cast<float*>(static_cast<char*>(mapped) + fpColor.Offset + y * fpColor.Footprint.RowPitch);
                for (UINT x = 0; x < sw; ++x) {
                    const bool inside = (int(x) >= cx - 8 && int(x) < cx + 8 && int(y) >= cy - 8 && int(y) < cy + 8);
                    const float v = inside ? 0.9f : 0.05f;
                    row[x * 4 + 0] = v; row[x * 4 + 1] = v; row[x * 4 + 2] = v; row[x * 4 + 3] = 1.0f;
                }
            }
            up->Unmap(0, nullptr);
        };
        fillSquare(curUp.Get(), 34, 34); // top-left corner at (26, 26), dead-center of flow cell (6, 6)
        fillSquare(prevUp.Get(), 40, 30); // prevPos - curPos = (+6, -4)

        auto flowDesc = texture; flowDesc.Width = fw; flowDesc.Height = fh; flowDesc.Format = DXGI_FORMAT_R32G32_FLOAT;
        auto depthDesc = texture; depthDesc.Width = sw; depthDesc.Height = sh; depthDesc.Format = DXGI_FORMAT_R32_FLOAT;
        auto mvDesc = texture; mvDesc.Width = sw; mvDesc.Height = sh; mvDesc.Format = DXGI_FORMAT_R32G32_FLOAT;
        demand(device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &flowDesc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&flowTex)));
        demand(device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &depthDesc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&depthTex)));
        demand(device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &mvDesc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&motionTex)));
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fpDepth{}, fpMv{};
        UINT64 depthBytes{}, mvBytes{};
        device->GetCopyableFootprints(&depthDesc, 0, 1, 0, &fpDepth, &rows, &rowbytes, &depthBytes);
        device->GetCopyableFootprints(&mvDesc, 0, 1, 0, &fpMv, &rows, &rowbytes, &mvBytes);
        auto rbD = buffer; rbD.Width = depthBytes;
        auto rbM = buffer; rbM.Width = mvBytes;
        demand(device->CreateCommittedResource(&read_heap, D3D12_HEAP_FLAG_NONE, &rbD, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbDepth)));
        demand(device->CreateCommittedResource(&read_heap, D3D12_HEAP_FLAG_NONE, &rbM, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&rbMotion)));

        demand(allocator->Reset());
        demand(list->Reset(allocator.Get(), nullptr));
        D3D12_TEXTURE_COPY_LOCATION dCur{curTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION sCur{curUp.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, fpColor};
        D3D12_TEXTURE_COPY_LOCATION dPrev{prevTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION sPrev{prevUp.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, fpColor};
        list->CopyTextureRegion(&dCur, 0, 0, 0, &sCur, nullptr);
        list->CopyTextureRegion(&dPrev, 0, 0, 0, &sPrev, nullptr);
        transition(list.Get(), curTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(list.Get(), prevTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

        codec.begin_recording();
        DlssNrConstants fc{};
        fc.Mode = DlssNrMode_SyntheticFlowCoarse;
        fc.Width = fw; fc.Height = fh; fc.GuideWidth = sw; fc.GuideHeight = sh; fc.Passthrough = 1u;
        if (!codec.Dispatch(list.Get(), fc, curTex.Get(), prevTex.Get(), nullptr, nullptr, nullptr, flowTex.Get(), nullptr))
            throw std::runtime_error("synthetic flow coarse dispatch");
        transition(list.Get(), flowTex.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        DlssNrConstants sg{};
        sg.Mode = DlssNrMode_SyntheticGuides;
        sg.Width = sw; sg.Height = sh;
        if (!codec.Dispatch(list.Get(), sg, flowTex.Get(), nullptr, nullptr, nullptr, nullptr, depthTex.Get(), motionTex.Get()))
            throw std::runtime_error("synthetic guides dispatch");
        transition(list.Get(), depthTex.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        transition(list.Get(), motionTex.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION rdDst{rbDepth.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, fpDepth};
        D3D12_TEXTURE_COPY_LOCATION rdSrc{depthTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION rmDst{rbMotion.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, fpMv};
        D3D12_TEXTURE_COPY_LOCATION rmSrc{motionTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        list->CopyTextureRegion(&rdDst, 0, 0, 0, &rdSrc, nullptr);
        list->CopyTextureRegion(&rmDst, 0, 0, 0, &rmSrc, nullptr);
        demand(list->Close());
        codec.end_recording();
        queue->ExecuteCommandLists(1, submitted);
        demand(queue->Signal(fence.Get(), ++serial));
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        demand(fence->SetEventOnCompletion(serial, event));
        waited = WaitForSingleObject(event, 10000);
        CloseHandle(event);
        if (waited != WAIT_OBJECT_0) throw std::runtime_error("synthetic guides GPU retirement");

        D3D12_RANGE rdRange{0, size_t(depthBytes)};
        demand(rbDepth->Map(0, &rdRange, &mapped));
        const float dVal = *reinterpret_cast<const float*>(static_cast<const char*>(mapped) + fpDepth.Offset + 32 * fpDepth.Footprint.RowPitch + 32 * 4);
        rbDepth->Unmap(0, &empty);
        if (std::fabs(dVal - 0.5f) > 1e-4f) throw std::runtime_error("synthetic fallback depth must be 0.5");

        D3D12_RANGE rmRange{0, size_t(mvBytes)};
        demand(rbMotion->Map(0, &rmRange, &mapped));
        auto mvAt = [&](UINT x, UINT y) {
            return reinterpret_cast<const float*>(static_cast<const char*>(mapped) + fpMv.Offset + y * fpMv.Footprint.RowPitch + x * 8);
        };
        const float* flatMv = mvAt(2, 2);
        const float* cornerMv = mvAt(26, 26); // top-left corner of bright square has strong 2D contrast
        if (std::fabs(flatMv[0]) > 0.01f || std::fabs(flatMv[1]) > 0.01f)
            throw std::runtime_error("synthetic flow flat background must be zero");
        if (std::fabs(cornerMv[0] - 6.0f) > 1.5f || std::fabs(cornerMv[1] - (-4.0f)) > 1.5f) {
            char msg[128]{};
            std::snprintf(msg, sizeof(msg), "synthetic flow corner got (%.2f, %.2f), expected (+6, -4)", cornerMv[0], cornerMv[1]);
            throw std::runtime_error(msg);
        }
        rbMotion->Unmap(0, &empty);
        verified += 3;

        // Also verify DlssNrMode_SyntheticGuides with Passthrough=1u + real OpenXR depth ROI.
        ComPtr<ID3D12Resource> xrDepthTex, xrDepthUp;
        auto xrDepthDesc = depthDesc; xrDepthDesc.Flags = D3D12_RESOURCE_FLAG_NONE;
        demand(device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &xrDepthDesc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&xrDepthTex)));
        auto upD = buffer; upD.Width = depthBytes;
        demand(device->CreateCommittedResource(&upload_heap, D3D12_HEAP_FLAG_NONE, &upD, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&xrDepthUp)));
        {
            void* p{}; demand(xrDepthUp->Map(0, &empty, &p));
            for (UINT y = 0; y < sh; ++y) {
                auto* row = reinterpret_cast<float*>(static_cast<char*>(p) + fpDepth.Offset + y * fpDepth.Footprint.RowPitch);
                for (UINT x = 0; x < sw; ++x) row[x] = 0.1f + 0.005f * float(x) + 0.002f * float(y);
            }
            xrDepthUp->Unmap(0, nullptr);
        }
        demand(allocator->Reset());
        demand(list->Reset(allocator.Get(), nullptr));
        D3D12_TEXTURE_COPY_LOCATION dXrD{xrDepthTex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {}};
        D3D12_TEXTURE_COPY_LOCATION sXrD{xrDepthUp.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, fpDepth};
        list->CopyTextureRegion(&dXrD, 0, 0, 0, &sXrD, nullptr);
        transition(list.Get(), xrDepthTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transition(list.Get(), depthTex.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        transition(list.Get(), motionTex.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        codec.begin_recording();
        DlssNrConstants sgXr{};
        sgXr.Mode = DlssNrMode_SyntheticGuides;
        sgXr.Width = sw; sgXr.Height = sh;
        sgXr.DepthX = 16; sgXr.DepthY = 8; sgXr.DepthWidth = 32; sgXr.DepthHeight = 32;
        sgXr.Passthrough = 1u;
        if (!codec.Dispatch(list.Get(), sgXr, flowTex.Get(), xrDepthTex.Get(), nullptr, nullptr, nullptr, depthTex.Get(), motionTex.Get()))
            throw std::runtime_error("synthetic guides with xr depth dispatch");
        transition(list.Get(), depthTex.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyTextureRegion(&rdDst, 0, 0, 0, &rdSrc, nullptr);
        demand(list->Close());
        codec.end_recording();
        queue->ExecuteCommandLists(1, submitted);
        demand(queue->Signal(fence.Get(), ++serial));
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        demand(fence->SetEventOnCompletion(serial, event));
        waited = WaitForSingleObject(event, 10000);
        CloseHandle(event);
        if (waited != WAIT_OBJECT_0) throw std::runtime_error("synthetic guides xr depth GPU retirement");
        demand(rbDepth->Map(0, &rdRange, &mapped));
        const float xrDVal = *reinterpret_cast<const float*>(static_cast<const char*>(mapped) + fpDepth.Offset + 32 * fpDepth.Footprint.RowPitch + 32 * 4);
        rbDepth->Unmap(0, &empty);
        // Output (32, 32) of 64x64 -> UV (32.5/64, 32.5/64) -> ROI (16 + 16, 8 + 16) = (32, 24)
        const float expectedXrD = 0.1f + 0.005f * 32.0f + 0.002f * 24.0f;
        if (std::fabs(xrDVal - expectedXrD) > 0.006f) {
            char msg[128]{};
            std::snprintf(msg, sizeof(msg), "synthetic xr depth ROI got %.4f, expected %.4f", xrDVal, expectedXrD);
            throw std::runtime_error(msg);
        }
        verified += 1;
    }
    unsigned errors{};
    if(messages)for(UINT64 i=0;i<messages->GetNumStoredMessages();++i) {
        SIZE_T size{};messages->GetMessage(i,nullptr,&size);std::vector<char> storage(size);
        auto* message=reinterpret_cast<D3D12_MESSAGE*>(storage.data());demand(messages->GetMessage(i,message,&size));
        if(message->Severity==D3D12_MESSAGE_SEVERITY_ERROR||message->Severity==D3D12_MESSAGE_SEVERITY_CORRUPTION) {
            ++errors;printf("D3D12 validation: %s\n",message->pDescription);
        }
    }
    printf("NR WARP codec: %u pixels bit-identical, %u validation errors\n",verified,errors);return errors?1:0;
}catch(const std::exception& failure){printf("NR WARP codec FAIL: %s\n",failure.what());return 1;}
