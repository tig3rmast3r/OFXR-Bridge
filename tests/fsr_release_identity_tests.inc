// Actual layer release + guide refresh with owned WARP snapshots. No fake
// resolver or generator is substituted. First discovery deliberately is RIGHT.
void fsr_release_identity_test(bool foveated=false, bool hybrid=false) {
    using Microsoft::WRL::ComPtr;
    const auto original_settings = xrfg::embedded::snapshot().desired;
    auto s = session(); s->presenter_active = false;
    s->graphics_binding = SessionGraphicsBinding::d3d12;
    s->frame_generation_mode = xrfg::D3D12FrameGenerationMode::fsr3;
    s->dlss_motion_vectors = true; s->menu_enabled = true;
    check(strict_fsr_release_guides(*s), "ordinary native FSR opts into exact guides");
    s->graphics_binding = SessionGraphicsBinding::d3d11;
    check(!strict_fsr_release_guides(*s), "D11 receipt path preserved");
    s->graphics_binding = SessionGraphicsBinding::d3d12; s->luke_afw_enabled = true;
    check(!strict_fsr_release_guides(*s), "Luke/AFW path preserved"); s->luke_afw_enabled = false;
    if(hybrid) {
        s->frame_generation_mode=xrfg::D3D12FrameGenerationMode::ofxr;
        s->hybrid_requested=true;
        check(strict_release_eye_identity(*s) && !strict_fsr_release_guides(*s),
              "Hybrid keeps stable eyes without FSR placement restrictions");
    }
    ComPtr<IDXGIFactory4> factory; ComPtr<IDXGIAdapter> adapter;
    check(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) &&
        SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))), "FSR WARP adapter");
    check(SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0,
        IID_PPV_ARGS(&s->d3d12_device))), "FSR WARP device");
    D3D12_COMMAND_QUEUE_DESC queue{};
    check(SUCCEEDED(s->d3d12_device->CreateCommandQueue(&queue,
        IID_PPV_ARGS(&s->d3d12_queue))), "FSR producer queue");
    const auto texture = [&] {
        D3D12_RESOURCE_DESC d{}; d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = d.Height = 32; d.DepthOrArraySize = d.MipLevels = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1;
        D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        ComPtr<ID3D12Resource> r;
        check(SUCCEEDED(s->d3d12_device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,
            &d,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&r))), "FSR fixture image");
        return r;
    };
    auto sr_color = texture(), motion = texture(), depth = texture();
    std::array<std::shared_ptr<SwapchainState>,2> chains;
    s->dispatch->release_swapchain_image = [](XrSwapchain,const XrSwapchainImageReleaseInfo*) -> XrResult {return XR_SUCCESS;};
    for (unsigned eye=0;eye<2;++eye) {
        XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        info.width=info.height=foveated?128:32;info.arraySize=info.faceCount=info.mipCount=info.sampleCount=1;
        info.format=DXGI_FORMAT_R8G8B8A8_UNORM;
        auto chain=std::make_shared<SwapchainState>(s,info);
        chain->handle=reinterpret_cast<XrSwapchain>(std::uintptr_t(0x4640+eye));
        if(foveated) {
            auto desc=texture()->GetDesc();desc.Width=desc.Height=128;
            D3D12_HEAP_PROPERTIES heap{};heap.Type=D3D12_HEAP_TYPE_DEFAULT;
            ComPtr<ID3D12Resource> color;
            check(SUCCEEDED(s->d3d12_device->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,
                &desc,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&color))),"foveated XR color");
            chain->enumerated_d3d12_images.push_back(color);
        } else chain->enumerated_d3d12_images.push_back(texture()); chain->enumerated_image_count=1;
        chain->d3d12_history=std::make_shared<xrfg::D3D12SwapchainHistory>();
        ID3D12Resource* image=chain->enumerated_d3d12_images[0].Get();
        check(SUCCEEDED(chain->d3d12_history->initialize(s->d3d12_device.Get(),s->d3d12_queue.Get(),
            std::span<ID3D12Resource* const>(&image,1),D3D12_RESOURCE_STATE_COMMON)), "FSR owned color history");
        chains[eye]=chain; std::scoped_lock lock(g_state_mutex);g_swapchains[chain->handle]=chain;
    }
    struct Cleanup {
        std::array<std::shared_ptr<SwapchainState>,2>& chains;
        xrfg::embedded::Settings previous;
        ~Cleanup() {
            for(auto& chain:chains) if(chain && chain->d3d12_history)
                static_cast<void>(chain->d3d12_history->wait_for_idle());
            xrfg::configure_dlss_motion_vector_tracking(false);
            xrfg::retire_disabled_dlss_motion_vector_resources();
            static_cast<void>(xrfg_fixture::request_control(previous));
            std::scoped_lock lock(g_state_mutex);
            for(auto& chain:chains) if(chain) g_swapchains.erase(chain->handle);
        }
    } cleanup{chains,original_settings};
    ProjectionSnapshot projection;projection.layers.resize(1);projection.layers[0].views.resize(2);
    for(unsigned eye=0;eye<2;++eye) {
        auto& v=projection.layers[0].views[eye];v.pose.orientation.w=1;
        v.subImage.swapchain=chains[eye]->handle;
        const int extent=foveated?128:32;v.subImage.imageRect.extent={extent,extent};
        if(foveated)v.fov={-.785398163F,.785398163F,.785398163F,-.785398163F};
    }
    auto mappings=build_projection_resource_mappings(projection);
    check(mappings.ready(), "FSR stereo mappings");note_projection_eyes(projection,mappings);
    xrfg::configure_dlss_motion_vector_tracking(true);
    ComPtr<ID3D12CommandAllocator> allocator;ComPtr<ID3D12GraphicsCommandList> list;ComPtr<ID3D12Fence> fence;
    check(SUCCEEDED(s->d3d12_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&allocator))) &&
        SUCCEEDED(s->d3d12_device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,allocator.Get(),nullptr,IID_PPV_ARGS(&list))) &&
        SUCCEEDED(list->Close()) && SUCCEEDED(s->d3d12_device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence))), "FSR recording context");
    std::uint64_t cursor{};
    std::vector<std::shared_ptr<const xrfg::DlssMotionVectorFrame>> publications;
    const auto publish=[&](unsigned eye,bool reset=false) {
        check(SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator.Get(),nullptr)), "FSR producer reset");
        xrfg::DlssMotionVectorPublication p{};p.stream=eye?46411:46422;
        p.output=sr_color.Get();p.motion_vectors=motion.Get();p.depth=depth.Get();
        p.output_width=p.output_height=p.motion_width=p.motion_height=p.depth_width=p.depth_height=32;
        p.producer_queue=s->d3d12_queue.Get();p.producer_command_list=list.Get();
        p.resource_state=p.depth_resource_state=D3D12_RESOURCE_STATE_COMMON;
        p.jitter_x=eye?.75F:.25F;p.jitter_y=.5F;p.reset=reset;
        if(foveated) {
            p.camera_data_valid=p.camera_matrices_valid=true;
            p.camera_view_to_clip={1,0,0,0, 0,1,0,0, 0,0,1.001F,1, 0,0,-.1001F,0};
            p.camera_position={eye?.03F:-.03F,0,0};
            p.camera_right={1,0,0};p.camera_up={0,1,0};p.camera_forward={0,0,1};
        }
        auto frame=xrfg::publish_dlss_motion_vectors(p);check(bool(frame), "FSR native publication");publications.push_back(frame);
        check(SUCCEEDED(list->Close()), "FSR producer close");ID3D12CommandList* lists[]={list.Get()};
        s->d3d12_queue->ExecuteCommandLists(1,lists);
        xrfg::report_dlss_motion_vector_submission(s->d3d12_queue.Get(),1,lists);
        check(SUCCEEDED(s->d3d12_queue->Signal(fence.Get(),++cursor)) &&
            SUCCEEDED(wait_composition_fence(fence.Get(),cursor)), "FSR producer completion");
        return frame;
    };
    const auto release=[&](unsigned eye) {
        auto& chain=chains[eye];chain->acquired_indices.push_back(0);chain->waited_count=1;
        XrSwapchainImageReleaseInfo info{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        check(XR_SUCCEEDED(layer_release_swapchain_image_impl(chain->handle,&info)), "actual FSR release");
        check(chain->last_released_capture.has_value(), "FSR color captured at release");
    };
    const auto refresh=[&] {refresh_release_bound_projection_guides(*s,projection,mappings);};
    const auto verify=[&] {
        for(unsigned eye=0;eye<2;++eye) {
            auto g=chains[eye]->last_released_motion_vectors;
            check(g && g->eye_count==1 && g->eyes[0]->stream==(eye?46411:46422), "FSR never follows discovery order");
            if(foveated) {
                check(g->eyes[0]->placed && g->eyes[0]->output_width==128 &&
                    g->eyes[0]->motion_width==32 && xrfg::fsr_guide_regions(*g->eyes[0]),
                    "FSR foveated camera placement/guide ROI");
            }
            check(g->eyes[0]->jitter_x==(eye?.75F:.25F), "FSR uses this eye's exact jitter snapshot");
            const auto original=std::find_if(publications.begin(),publications.end(),[&](const auto& native){
                return native->stream==g->eyes[0]->stream && native->epoch==g->eyes[0]->epoch && native->serial==g->eyes[0]->serial;});
            check(original!=publications.end() && (*original)->previous_serial==g->eyes[0]->previous_serial,
                  "two independent eye streams retain their actual previous serial, never shared-stream minus two");
            check(g->eyes[0]->publication<=chains[eye]->release_publication &&
                g->eyes[0]->producer_fence && g->eyes[0]->producer_fence_value, "FSR keeps exact release/submission ownership");
        }
    };
    publish(1);publish(0);release(0);release(1);refresh();
    if(!foveated)check(!chains[0]->last_released_motion_vectors && !chains[1]->last_released_motion_vectors,
        "ambiguous both-before-release startup must bypass");
    // The old path has a concrete wrong-eye result on the same snapshots.
    auto legacy=xrfg::resolve_dlss_motion_vectors(chains[0]->enumerated_d3d12_images[0].Get(),s->d3d12_queue.Get(),0);
    if(!foveated)check(legacy && legacy->eyes[0]->stream==46411, "baseline reproduces right guides assigned to left");
    publish(1);release(1);publish(0);release(0);refresh();verify();
    publish(1);publish(0);release(0);release(1);refresh();verify();
    if(!foveated) {
        // A release can fall between the two native streams while their
        // evaluation order changes. This MUST NOT exchange learned eyes.
        publish(0);release(1);publish(1);release(0);refresh();verify();
        publish(1);release(0);publish(0);release(1);refresh();verify();
    }
    const auto left_identity=chains[0]->fsr_eye_identity;
    for (int mode : {2,1}) {
        auto desired=xrfg::embedded::snapshot().desired;desired.enabled=false;desired.frame_generation=mode;desired.motion_vectors=1;
        check(xrfg_fixture::request_control(desired), "real generator switch request");
        check(SUCCEEDED(apply_embedded_control(s)), "real generator switch application");
    }
    check(chains[0]->fsr_eye_identity.stream==left_identity.stream, "route switches retain verified stream identity");
    // The route switch deliberately paused the real canonical controls. Resume
    // through that same API: changing only the private session bool would leave
    // the owned-guide capture gate correctly disabled by the global OFF state.
    auto resumed=xrfg::embedded::snapshot().desired;
    resumed.enabled=true;resumed.frame_generation=1;resumed.hybrid=false;resumed.motion_vectors=1;
    check(xrfg_fixture::request_control(resumed),"resume actual canonical FSR controls");
    check(SUCCEEDED(apply_embedded_control(s)),"apply actual FSR resume after paused route switch");
    // Owned temporal snapshots were retired while OFF. The first exact
    // right/left releases establish the resumed epoch before both-before-release
    // ordering can use the learned identities again.
    publish(1);release(1);publish(0);release(0);refresh();verify();
    publish(1);publish(0);release(0);release(1);refresh();verify();
    publish(1);publish(0,true);release(0);release(1);refresh();
    if(!foveated)check(!chains[0]->last_released_motion_vectors, "reset epoch cannot reuse learned eye identity");
    else check(chains[0]->last_released_motion_vectors &&
        chains[0]->last_released_motion_vectors->eyes[0]->epoch!=left_identity.epoch,
        "camera-proven reset must retain the new epoch rather than old history");
    publish(1);release(1);publish(0);release(0);refresh();verify();
    if(!foveated) {
        publish(0,true);release(1);publish(1);release(0);refresh();
        check(!chains[0]->last_released_motion_vectors,
              "an active stream reset cannot rebind its eye to the opposite stream");
        check(chains[1]->last_released_motion_vectors &&
              chains[1]->last_released_motion_vectors->eyes[0]->stream==46411,
              "the other eye keeps its stream while this eye resets");
        publish(1);release(1);publish(0);release(0);refresh();verify();
    }
    std::swap(projection.layers[0].views[0].subImage,projection.layers[0].views[1].subImage);
    mappings=build_projection_resource_mappings(projection);note_projection_eyes(projection,mappings);
    check(chains[0]->fsr_eye_identity.stream==0 && chains[1]->fsr_eye_identity.stream==0, "changed eye layout clears learned identity");
    for(auto& chain:chains) check(SUCCEEDED(chain->d3d12_history->wait_for_idle()), "FSR final history drain");
    xrfg::configure_dlss_motion_vector_tracking(false);xrfg::retire_disabled_dlss_motion_vector_resources();
    {std::scoped_lock lock(g_state_mutex);for(auto& chain:chains)g_swapchains.erase(chain->handle);}
    std::cout<<"FSR actual layer: wrong-eye baseline reproduced; right-first releases corrected; learned both-before-release; native switches; reset/layout rejection; exact GPU fences PASS\n";
}

// MSFS 2024 VR exit -> re-entry regression test:
// 1. reset_swapchain_bookkeeping clears fsr_eye_identity / release_publication
//    and session->eye_release_publication.
// 2. layer_destroy_session_impl (last session) disables DLSS tracking and
//    retires stale streams + eye_orders so Flight 2 starts clean.
// 3. On Flight 2 Frame 1 with a tied release on symmetric FOV (Bigscreen Beyond),
//    refresh_release_bound_projection_guides does NOT permanently latch an
//    unverified tie into fsr_eye_identity, attaches alternate for pixel-voting,
//    and locks the true Left/Right streams once verified.
// 4. On Flight 2 Frame 1 with asymmetric OpenXR FOV and reversed first_publication
//    + tied releases, refresh_release_bound_projection_guides immediately picks
//    and latches the true Left/Right streams.
void msfs_vr_reentry_eye_order_test() {
    using Microsoft::WRL::ComPtr;
    const auto original_settings = xrfg::embedded::snapshot().desired;
    auto make_session = [&](XrSession handle) {
        auto s = session();
        s->handle = handle;
        s->presenter_active = false;
        s->graphics_binding = SessionGraphicsBinding::d3d12;
        s->frame_generation_mode = xrfg::D3D12FrameGenerationMode::ofxr;
        s->hybrid_requested = true;
        s->dlss_motion_vectors = true;
        s->menu_enabled = true;
        s->dispatch->release_swapchain_image = [](XrSwapchain, const XrSwapchainImageReleaseInfo*) -> XrResult { return XR_SUCCESS; };
        s->dispatch->destroy_session = [](XrSession) -> XrResult { return XR_SUCCESS; };
        ComPtr<IDXGIFactory4> factory; ComPtr<IDXGIAdapter> adapter;
        check(SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))) &&
            SUCCEEDED(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter))), "MSFS re-entry WARP adapter");
        check(SUCCEEDED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0,
            IID_PPV_ARGS(&s->d3d12_device))), "MSFS re-entry WARP device");
        D3D12_COMMAND_QUEUE_DESC queue{};
        check(SUCCEEDED(s->d3d12_device->CreateCommandQueue(&queue,
            IID_PPV_ARGS(&s->d3d12_queue))), "MSFS re-entry queue");
        {
            std::scoped_lock lock(g_state_mutex);
            g_sessions[handle] = s;
        }
        return s;
    };
    auto make_texture = [](ID3D12Device* dev) {
        D3D12_RESOURCE_DESC d{}; d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = d.Height = 32; d.DepthOrArraySize = d.MipLevels = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1;
        D3D12_HEAP_PROPERTIES heap{}; heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        ComPtr<ID3D12Resource> r;
        check(SUCCEEDED(dev->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE,
            &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r))), "MSFS re-entry texture");
        return r;
    };
    auto make_projection = [](float l, float r, float u, float d) {
        std::array<float, 16> m{};
        m[0] = 2.0F / (r - l); m[5] = 2.0F / (u - d);
        m[8] = -(r + l) / (r - l); m[9] = -(u + d) / (u - d);
        m[11] = 1.0F; m[14] = 0.1F;
        return m;
    };
    struct Cleanup {
        xrfg::embedded::Settings previous;
        ~Cleanup() {
            xrfg::configure_dlss_motion_vector_tracking(false);
            xrfg::retire_disabled_dlss_motion_vector_resources();
            static_cast<void>(xrfg_fixture::request_control(previous));
            std::scoped_lock lock(g_state_mutex);
            g_swapchains.clear();
            g_sessions.clear();
        }
    } cleanup{original_settings};

    // Flight 1: create session, establish eye_orders & fsr_eye_identity, then
    // verify reset_swapchain_bookkeeping and layer_destroy_session_impl clear all.
    auto s1 = make_session(reinterpret_cast<XrSession>(0x5801));
    std::array<std::shared_ptr<SwapchainState>, 2> chains1;
    for (unsigned eye = 0; eye < 2; ++eye) {
        XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        info.width = info.height = 32; info.arraySize = info.faceCount = info.mipCount = info.sampleCount = 1;
        info.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        auto chain = std::make_shared<SwapchainState>(s1, info);
        chain->handle = reinterpret_cast<XrSwapchain>(std::uintptr_t(0x5810 + eye));
        chain->enumerated_d3d12_images.push_back(make_texture(s1->d3d12_device.Get()));
        chain->enumerated_image_count = 1;
        chain->d3d12_history = std::make_shared<xrfg::D3D12SwapchainHistory>();
        ID3D12Resource* img = chain->enumerated_d3d12_images[0].Get();
        check(SUCCEEDED(chain->d3d12_history->initialize(s1->d3d12_device.Get(), s1->d3d12_queue.Get(),
            std::span<ID3D12Resource* const>(&img, 1), D3D12_RESOURCE_STATE_COMMON)), "Flight 1 history");
        chain->fsr_eye_identity = {true, 7001 + eye, 1};
        chain->release_publication = 42 + eye;
        chains1[eye] = chain;
        std::scoped_lock lock(g_state_mutex);
        g_swapchains[chain->handle] = chain;
    }
    s1->eye_release_publication[0].store(42);
    s1->eye_release_publication[1].store(43);
    xrfg::configure_dlss_motion_vector_tracking(true);
    for (int m = 0; m < 200 && xrfg::dlss_eye_order_left(7001, 7002) == 0; ++m)
        xrfg::report_dlss_eye_order(0, 7001, 7002, 3000, 100, 3200);
    check(xrfg::dlss_eye_order_left(7001, 7002) == 7001, "Flight 1 eye_orders setup");

    // xrEndSession / xrBeginSession bookkeeping reset must clear swapchain eye identity.
    reset_swapchain_bookkeeping(s1);
    check(chains1[0]->fsr_eye_identity.stream == 0 && chains1[1]->fsr_eye_identity.stream == 0 &&
          chains1[0]->release_publication == 0 && chains1[1]->release_publication == 0 &&
          s1->eye_release_publication[0].load() == 0 && s1->eye_release_publication[1].load() == 0,
        "reset_swapchain_bookkeeping did not clear fsr_eye_identity or release watermarks");

    // Destroying the last session must disable tracking and clear eye_orders.
    check(XR_SUCCEEDED(layer_destroy_session_impl(s1->handle)), "Flight 1 destroy_session");
    check(xrfg::dlss_eye_order_left(7001, 7002) == 0,
        "layer_destroy_session_impl did not clear stale Flight 1 eye_orders");
    check(xrfg::dlss_motion_vector_statistics().status == xrfg::DlssMotionVectorStatus::disabled,
        "layer_destroy_session_impl did not disable DLSS tracking when last session ended");

    // Flight 2: re-enter VR with a new session, symmetric FOV, reversed first_publication,
    // and Frame-1 tied release. Must NOT latch swapped fsr_eye_identity on the tie!
    auto s2 = make_session(reinterpret_cast<XrSession>(0x5802));
    auto sr_color = make_texture(s2->d3d12_device.Get());
    auto motion = make_texture(s2->d3d12_device.Get());
    auto depth = make_texture(s2->d3d12_device.Get());
    std::array<std::shared_ptr<SwapchainState>, 2> chains2;
    for (unsigned eye = 0; eye < 2; ++eye) {
        XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        info.width = info.height = 32; info.arraySize = info.faceCount = info.mipCount = info.sampleCount = 1;
        info.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        auto chain = std::make_shared<SwapchainState>(s2, info);
        chain->handle = reinterpret_cast<XrSwapchain>(std::uintptr_t(0x5820 + eye));
        chain->enumerated_d3d12_images.push_back(make_texture(s2->d3d12_device.Get()));
        chain->enumerated_image_count = 1;
        chain->d3d12_history = std::make_shared<xrfg::D3D12SwapchainHistory>();
        ID3D12Resource* img = chain->enumerated_d3d12_images[0].Get();
        check(SUCCEEDED(chain->d3d12_history->initialize(s2->d3d12_device.Get(), s2->d3d12_queue.Get(),
            std::span<ID3D12Resource* const>(&img, 1), D3D12_RESOURCE_STATE_COMMON)), "Flight 2 history");
        chains2[eye] = chain;
        std::scoped_lock lock(g_state_mutex);
        g_swapchains[chain->handle] = chain;
    }
    ProjectionSnapshot proj; proj.layers.resize(1); proj.layers[0].views.resize(2);
    for (unsigned eye = 0; eye < 2; ++eye) {
        auto& v = proj.layers[0].views[eye];
        v.pose.orientation.w = 1.0F;
        v.subImage.swapchain = chains2[eye]->handle;
        v.subImage.imageRect.extent = {32, 32};
        v.fov = {-0.785398163F, 0.785398163F, 0.785398163F, -0.785398163F}; // symmetric (Bigscreen Beyond)
    }
    auto mappings = build_projection_resource_mappings(proj);
    check(mappings.ready(), "Flight 2 mappings");
    note_projection_eyes(proj, mappings);
    xrfg::configure_dlss_motion_vector_tracking(true);

    ComPtr<ID3D12CommandAllocator> allocator; ComPtr<ID3D12GraphicsCommandList> list; ComPtr<ID3D12Fence> fence;
    check(SUCCEEDED(s2->d3d12_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) &&
        SUCCEEDED(s2->d3d12_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) &&
        SUCCEEDED(list->Close()) &&
        SUCCEEDED(s2->d3d12_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))), "Flight 2 cmd context");
    std::uint64_t fence_val = 0;
    auto publish_eye = [&](std::uint64_t stream, float l, float r, float x) {
        check(SUCCEEDED(allocator->Reset()) && SUCCEEDED(list->Reset(allocator.Get(), nullptr)), "Flight 2 list reset");
        xrfg::DlssMotionVectorPublication p{};
        p.stream = stream; p.output = sr_color.Get(); p.motion_vectors = motion.Get(); p.depth = depth.Get();
        p.output_width = p.output_height = p.motion_width = p.motion_height = p.depth_width = p.depth_height = 32;
        p.producer_queue = s2->d3d12_queue.Get(); p.producer_command_list = list.Get();
        p.resource_state = p.depth_resource_state = D3D12_RESOURCE_STATE_COMMON;
        p.camera_view_to_clip = make_projection(l, r, 1.0F, -1.0F);
        p.camera_position = {x, 0.0F, 0.0F};
        p.camera_right = {1.0F, 0.0F, 0.0F}; p.camera_up = {0.0F, 1.0F, 0.0F}; p.camera_forward = {0.0F, 0.0F, 1.0F};
        p.camera_data_valid = p.camera_matrices_valid = true;
        check(xrfg::publish_dlss_motion_vectors(p) != nullptr, "Flight 2 publish");
        check(SUCCEEDED(list->Close()), "Flight 2 list close");
        ID3D12CommandList* lists[] = {list.Get()};
        s2->d3d12_queue->ExecuteCommandLists(1, lists);
        xrfg::report_dlss_motion_vector_submission(s2->d3d12_queue.Get(), 1, lists);
        check(SUCCEEDED(s2->d3d12_queue->Signal(fence.Get(), ++fence_val)) &&
              SUCCEEDED(wait_composition_fence(fence.Get(), fence_val)), "Flight 2 fence");
    };
    auto release_eye = [&](unsigned eye) {
        auto& chain = chains2[eye];
        chain->acquired_indices.push_back(0); chain->waited_count = 1;
        XrSwapchainImageReleaseInfo info{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        check(XR_SUCCEEDED(layer_release_swapchain_image_impl(chain->handle, &info)), "Flight 2 release");
    };

    // Reversed first_publication (RIGHT=7102 before LEFT=7101) + tied releases:
    publish_eye(7102, -1.0F, 1.0F, 0.03F);
    publish_eye(7101, -1.0F, 1.0F, -0.03F);
    release_eye(0);
    release_eye(1);
    refresh_release_bound_projection_guides(*s2, proj, mappings);
    check(chains2[0]->fsr_eye_identity.stream == 0 && chains2[1]->fsr_eye_identity.stream == 0,
        "unverified tied release latched wrong fsr_eye_identity on Flight 2");
    check(chains2[0]->last_released_motion_vectors && chains2[0]->last_released_motion_vectors->alternate &&
          chains2[1]->last_released_motion_vectors && chains2[1]->last_released_motion_vectors->alternate,
        "symmetric Flight 2 tie did not attach alternate for pixel-voting");

    // Once pixel-voting decides 7101 is left, Flight 2 flips and latches cleanly!
    for (int m = 0; m < 200 && xrfg::dlss_eye_order_left(7101, 7102) == 0; ++m)
        xrfg::report_dlss_eye_order(0, 7102, 7101, 100, 3000, 3200);
    publish_eye(7102, -1.0F, 1.0F, 0.03F);
    publish_eye(7101, -1.0F, 1.0F, -0.03F);
    release_eye(0);
    release_eye(1);
    refresh_release_bound_projection_guides(*s2, proj, mappings);
    check(chains2[0]->last_released_motion_vectors && chains2[0]->last_released_motion_vectors->eyes[0]->stream == 7101 &&
          chains2[1]->last_released_motion_vectors && chains2[1]->last_released_motion_vectors->eyes[0]->stream == 7102 &&
          chains2[0]->fsr_eye_identity.stream == 7101 && chains2[1]->fsr_eye_identity.stream == 7102,
        "decided pixel-voting did not correct and latch Flight 2 eyes");

    // Now test asymmetric OpenXR FOV on Frame 1 with reversed first_publication + tied releases:
    xrfg::retire_dlss_motion_vector_stream(7101);
    xrfg::retire_dlss_motion_vector_stream(7102);
    reset_swapchain_bookkeeping(s2);
    proj.layers[0].views[0].fov = {std::atan(-1.2F), std::atan(0.8F), std::atan(1.0F), std::atan(-1.0F)};
    proj.layers[0].views[1].fov = {std::atan(-0.8F), std::atan(1.2F), std::atan(1.0F), std::atan(-1.0F)};
    publish_eye(7202, -0.8F, 1.2F, 0.03F);
    publish_eye(7201, -1.2F, 0.8F, -0.03F);
    release_eye(0);
    release_eye(1);
    refresh_release_bound_projection_guides(*s2, proj, mappings);
    check(chains2[0]->last_released_motion_vectors && chains2[0]->last_released_motion_vectors->eyes[0]->stream == 7201 &&
          chains2[1]->last_released_motion_vectors && chains2[1]->last_released_motion_vectors->eyes[0]->stream == 7202 &&
          chains2[0]->fsr_eye_identity.stream == 7201 && chains2[1]->fsr_eye_identity.stream == 7202,
        "asymmetric OpenXR FOV did not immediately resolve and latch Flight 2 eyes on tied release");

    check(XR_SUCCEEDED(layer_destroy_session_impl(s2->handle)), "Flight 2 destroy_session");
    std::cout << "MSFS VR re-entry eye order: session teardown reset, swapchain reset, symmetric tie voting, asymmetric FOV immediate latch PASS\n";
}
