// Included after find_session/find_dispatch. These are the layer's downstream
// transport functions, not a second public API layer. Per-session Dispatch is
// cloned: instance discovery and other runtimes retain their original table.
std::shared_ptr<SessionState> private_chain_owner(XrSwapchain handle) {
    // Reached from ~SessionState during g_sessions' static teardown (UEVR
    // exits without xrDestroySession) via the overlay's swapchain destroy.
    if(!registries_live())return {};
    std::scoped_lock lock(g_state_mutex);
    for(auto& [key,state]:g_sessions)
        if(state->private_runtime && state->private_runtime->owns(handle))return state;
    return {};
}
XrResult XRAPI_CALL private_runtime_wait(XrSession session,const XrFrameWaitInfo* info,XrFrameState* frame) {
    const auto state=find_session(session);if(!state)return XR_ERROR_HANDLE_INVALID;
    return state->private_runtime?state->private_runtime->wait_frame(info,frame):state->dispatch->wait_frame(session,info,frame);
}
XrResult XRAPI_CALL private_runtime_begin(XrSession session,const XrFrameBeginInfo* info) {
    const auto state=find_session(session);if(!state)return XR_ERROR_HANDLE_INVALID;
    return state->private_runtime?state->private_runtime->begin_frame(info):state->dispatch->begin_frame(session,info);
}
XrResult XRAPI_CALL private_runtime_end(XrSession session,const XrFrameEndInfo* info) {
    const auto state=find_session(session);if(!state)return XR_ERROR_HANDLE_INVALID;
    return state->private_runtime?state->private_runtime->end_frame(info):state->dispatch->end_frame(session,info);
}
XrResult XRAPI_CALL private_runtime_create(XrSession session,const XrSwapchainCreateInfo* info,XrSwapchain* handle) {
    const auto state=find_session(session);if(!state)return XR_ERROR_HANDLE_INVALID;
    return state->private_runtime?state->private_runtime->create_swapchain(info,handle):state->dispatch->create_swapchain(session,info,handle);
}
XrResult XRAPI_CALL private_overlay_create(XrSession session,const XrSwapchainCreateInfo* info,XrSwapchain* handle) {
    const auto state=find_session(session);if(!state)return XR_ERROR_HANDLE_INVALID;
    return state->private_runtime?state->private_runtime->create_optional_swapchain(info,handle):
        state->dispatch->create_swapchain(session,info,handle);
}
XrResult XRAPI_CALL private_runtime_destroy(XrSwapchain handle) {
    const auto state=private_chain_owner(handle);return state?state->private_runtime->destroy_swapchain(handle):XR_ERROR_HANDLE_INVALID;
}
XrResult XRAPI_CALL private_runtime_enumerate(XrSwapchain handle,std::uint32_t capacity,std::uint32_t* count,XrSwapchainImageBaseHeader* images) {
    const auto state=private_chain_owner(handle);return state?state->private_runtime->enumerate_images(handle,capacity,count,images):XR_ERROR_HANDLE_INVALID;
}
XrResult XRAPI_CALL private_runtime_acquire(XrSwapchain handle,const XrSwapchainImageAcquireInfo* info,std::uint32_t* index) {
    const auto state=private_chain_owner(handle);return state?state->private_runtime->acquire_image(handle,info,index):XR_ERROR_HANDLE_INVALID;
}
XrResult XRAPI_CALL private_overlay_acquire(XrSwapchain handle,const XrSwapchainImageAcquireInfo* info,std::uint32_t* index) {
    const auto state=private_chain_owner(handle);return state?state->private_runtime->try_acquire_image(handle,info,index):XR_ERROR_HANDLE_INVALID;
}
XrResult XRAPI_CALL private_overlay_destroy(XrSwapchain handle) {
    const auto state=private_chain_owner(handle);return state?state->private_runtime->try_destroy_swapchain(handle):XR_ERROR_HANDLE_INVALID;
}
XrResult XRAPI_CALL private_runtime_wait_image(XrSwapchain handle,const XrSwapchainImageWaitInfo* info) {
    const auto state=private_chain_owner(handle);return state?state->private_runtime->wait_image(handle,info):XR_ERROR_HANDLE_INVALID;
}
XrResult XRAPI_CALL private_runtime_release(XrSwapchain handle,const XrSwapchainImageReleaseInfo* info) {
    const auto state=private_chain_owner(handle);return state?state->private_runtime->release_image(handle,info):XR_ERROR_HANDLE_INVALID;
}
XrResult XRAPI_CALL private_runtime_get_proc(XrInstance instance,const char* name,PFN_xrVoidFunction* function) {
    const auto dispatch=find_dispatch(instance);
    if(!dispatch || !name || !function)return XR_ERROR_HANDLE_INVALID;
#define PRIVATE_PROC(n,f) if(std::strcmp(name,n)==0){*function=reinterpret_cast<PFN_xrVoidFunction>(f);return XR_SUCCESS;}
    PRIVATE_PROC("xrWaitFrame",private_runtime_wait)
    PRIVATE_PROC("xrBeginFrame",private_runtime_begin)
    PRIVATE_PROC("xrEndFrame",private_runtime_end)
    PRIVATE_PROC("xrCreateSwapchain",private_runtime_create)
    PRIVATE_PROC("xrDestroySwapchain",private_runtime_destroy)
    PRIVATE_PROC("xrEnumerateSwapchainImages",private_runtime_enumerate)
    PRIVATE_PROC("xrAcquireSwapchainImage",private_runtime_acquire)
    PRIVATE_PROC("xrWaitSwapchainImage",private_runtime_wait_image)
    PRIVATE_PROC("xrReleaseSwapchainImage",private_runtime_release)
#undef PRIVATE_PROC
    return dispatch->get_instance_proc_addr(instance,name,function);
}

// Optional UI must not wait for image readers while holding the UI/game GPU
// locks. Keep the application's public acquire contract unchanged.
XrResult XRAPI_CALL private_overlay_get_proc(XrInstance instance,const char* name,PFN_xrVoidFunction* function) {
    if(name && function && std::strcmp(name,"xrCreateSwapchain")==0){
        *function=reinterpret_cast<PFN_xrVoidFunction>(private_overlay_create);return XR_SUCCESS;
    }
    if(name && function && std::strcmp(name,"xrDestroySwapchain")==0){
        *function=reinterpret_cast<PFN_xrVoidFunction>(private_overlay_destroy);return XR_SUCCESS;
    }
    if(name && function && std::strcmp(name,"xrAcquireSwapchainImage")==0){
        *function=reinterpret_cast<PFN_xrVoidFunction>(private_overlay_acquire);return XR_SUCCESS;
    }
    return private_runtime_get_proc(instance,name,function);
}

HRESULT install_private_runtime(const std::shared_ptr<SessionState>& state) {
    if((state->afw_only && !state->independent_pacing) || !comparison_delivery_runtime(*state))return S_FALSE;
    // The endpoint owns D3D images. A session still on a non-D3D binding (a
    // Vulkan session the bridge declined, OpenGL) has no device for it: pass
    // the valid runtime session through instead of failing xrCreateSession.
#if !defined(_WIN64)
    // 0.2 V576 (extended in v1275 to allow Vulkan): the 32-bit layer bridges
    // D3D11 and Vulkan (promoted to D3D12). Leave any unbridged non-D3D
    // session (e.g. OpenGL or a Vulkan session the bridge declined) unbound
    // and pass through rather than failing xrCreateSession under Independent pacing.
    if(state->graphics_binding!=SessionGraphicsBinding::d3d11 &&
        state->graphics_binding!=SessionGraphicsBinding::d3d12) {
        state->independent_pacing=false;
        return S_FALSE;
    }
#endif
    if(state->graphics_binding!=SessionGraphicsBinding::d3d11 &&
        state->graphics_binding!=SessionGraphicsBinding::d3d12)return state->independent_pacing?E_NOTIMPL:S_FALSE;
    state->uevr_application=GetModuleHandleW(L"UEVRBackend.dll")!=nullptr;
    auto original=state->dispatch;
    xrfg::PrivateOpenXrRuntime::Options options;
    options.independent_pacing=state->independent_pacing;
    options.director_enabled=state->menu_enabled && xrfg::embedded::snapshot().desired.pacing_mode!=0;
    options.clean_bypass=all_image_effects_off(*state);
    options.share_source_native_sink=true;
    options.steamvr_runtime=original->steamvr_runtime;
    options.virtual_desktop_runtime=original->virtual_desktop_runtime;
    options.pimax_runtime=original->pimax_runtime;
    options.strandxr_runtime=original->strandxr_runtime;
    options.oculus_runtime=original->oculus_runtime;
    // Keep hold_shared_sink_until_end enabled only for runtimes that require
    // EndFrame before the next Acquire (Pimax OpenXR, unknown runtimes).
    options.hold_shared_sink_until_end=!(original->steamvr_runtime || original->virtual_desktop_runtime || original->strandxr_runtime || original->oculus_runtime);
    options.capacity=xrfg::embedded::snapshot().desired.increase_buffer?3:2;
    options.adaptive_buffer=original->steamvr_runtime;
    options.native_frame_contract=original->steamvr_runtime;
    options.native_adaptive_wait_lookahead=original->steamvr_runtime;
    options.native_director_only=original->steamvr_runtime;
    options.native_wait_for_prepared=original->steamvr_runtime &&
        xrfg::embedded::snapshot().desired.enabled && requested_ordered_multiframe(xrfg::embedded::snapshot().desired);
    if(state->independent_pacing) {
        options.director_enabled=false;options.adaptive_buffer=false;
        options.capacity=xrfg::kIndependentOutputCredits;
        options.native_frame_contract=false;options.native_director_only=false;
        options.native_adaptive_wait_lookahead=false;options.native_wait_for_prepared=false;
    }
    const auto initial_presentation=xrfg::embedded::snapshot().desired;
    options.native_aer_optical_handoff=state->luke_afw_enabled && initial_presentation.enabled &&
        initial_presentation.ofr && !initial_presentation.hybrid &&
        initial_presentation.frame_generation==0 && initial_presentation.rife_model<0;
    options.native_rife_handoff=xrfg::rife_native_handoff_required(original->steamvr_runtime,
        initial_presentation.enabled,initial_presentation.rife_model,initial_presentation.ofr);
    options.real={original->instance,state->handle,original->wait_frame,original->begin_frame,original->end_frame,
        original->create_swapchain,original->destroy_swapchain,original->enumerate_swapchain_images,
        original->acquire_swapchain_image,original->wait_swapchain_image,original->release_swapchain_image,
        original->convert_time_to_qpc};
    if(state->graphics_binding==SessionGraphicsBinding::d3d12 || state->d3d11_bridge || state->vulkan_bridge) {
        options.device12=state->d3d12_device.Get();
        options.producer_queue12=runtime_queue(*state);
        options.queue12=state->private_delivery_queue?state->private_delivery_queue.Get():options.producer_queue12;
        options.fg_copy_queue12=state->private_copy_queue.Get();
        // Session creation binds every private D12 endpoint to this exact
        // queue. Queue ordering proves runtime reads follow our final copies;
        // a runtime name must not add a CPU fence round trip to that contract.
        options.release_on_binding_queue_submit=state->independent_pacing &&
            state->private_delivery_queue.Get()!=nullptr;
    } else {options.device11=state->d3d11_device.Get();options.context11=state->d3d11_context.Get();}
    options.delivery_device11=state->private_delivery_device11.Get();
    options.delivery_context11=state->private_delivery_context11.Get();
    options.pipeline_d11_pair_copies=options.device11 && state->independent_pacing &&
        ((options.delivery_device11 && options.delivery_context11) || original->steamvr_runtime);
    options.release_on_d11_binding_submit=options.pipeline_d11_pair_copies &&
        options.delivery_device11 && options.delivery_context11;
    options.d11_release_readiness=options.device11 && (state->independent_pacing || (state->luke_afw_enabled && original->steamvr_runtime));
    // Common private admission, independent of pacing. Image storage is
    // unchanged; Legacy/AFW-only bypass installation of this endpoint.
    const std::weak_ptr<SessionState> weak=state;
    options.late_guided_readiness=[weak] {
        const auto owner=weak.lock();if(!owner)return false;
        const auto desired=xrfg::embedded::snapshot().desired;
        return owner->independent_pacing && owner->graphics_binding==SessionGraphicsBinding::d3d12 &&
            !owner->luke_afw_enabled && !desired.ofr && desired.rife_model<0 &&
            desired.frame_generation>=1 && desired.frame_generation<=3;
    };
    options.physical_period=[weak]() -> std::int64_t {
        if(auto s=weak.lock())if(s->steamvr_delivery)if(auto p=s->steamvr_delivery->cached_display_period())return p->count();
        return 0;
    };
    options.physical_clock=[weak]() -> std::optional<xrfg::PrivatePhysicalClock> {
        if(auto s=weak.lock())if(s->steamvr_delivery) {
            const auto anchor=s->steamvr_delivery->cached_vsync_anchor();
            const auto period=s->steamvr_delivery->cached_display_period();
            if(anchor && period)return xrfg::PrivatePhysicalClock{
                std::chrono::duration_cast<std::chrono::nanoseconds>(anchor->at.time_since_epoch()).count(),
                period->count(),anchor->frame_counter,anchor->streaming_vsync};
        }
        return {};
    };
    options.trace=[](int stage,std::uint64_t sequence,std::int64_t at,std::int64_t hold) {
#if defined(XRFG_SOFTWARE_OPTICAL_FIXTURE)
        if(stage==66)std::fprintf(stderr,"SHIPPING_DROP seq=%llu late_ms=%.4f due=%lld now=%lld\n",sequence,(hold-at)/1e6,at,hold);
        if(stage==1 || stage==4 || stage==5 || stage==10)
            std::fprintf(stderr,"SHIPPING_STAGE stage=%d seq=%llu at=%lld\n",stage,sequence,at);
#endif
        xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::presenter_transition,
            stage<0?5719:5710+stage,sequence,at,hold);
    };
    if(state->independent_pacing || original->virtual_desktop_runtime || original->runtime_name.find("Pimax OpenXR")!=std::string::npos) {
        state->runtime_acceptance=std::make_shared<xrfg::RuntimeAcceptanceRate>();
        const auto rate=state->runtime_acceptance;
        options.accepted_output=[rate](auto at){rate->accepted(at);};
    }
    options.trace_enabled=[]{return xrfg::bridge_flight_logger().enabled();};
    auto* const options_device12=options.device12;
    auto transport=std::make_shared<xrfg::PrivateOpenXrRuntime>(std::move(options));
    auto result=transport->initialize();
    const HRESULT removed=options_device12?options_device12->GetDeviceRemovedReason():S_OK;
    xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::steamvr_queue_configuration,
        588,static_cast<std::uint64_t>(transport->initialize_step()),
        static_cast<std::uint32_t>(result),static_cast<std::uint32_t>(removed));
    if(xrfg::bridge_flight_logger().enabled())xrfg::bridge_flight_logger().flush();
    if(FAILED(result))return result;
    if(XR_FAILED(transport->set_buffer_capacity(xrfg::embedded::snapshot().desired.increase_buffer?3:2,state->menu_enabled)))return E_FAIL;
    auto dispatch=std::make_shared<Dispatch>(*original);
    dispatch->inline_unless_pipelined=false; // common endpoint owns the runtime frame loop
    dispatch->wait_frame=private_runtime_wait;dispatch->begin_frame=private_runtime_begin;dispatch->end_frame=private_runtime_end;
    dispatch->create_swapchain=private_runtime_create;dispatch->destroy_swapchain=private_runtime_destroy;
    dispatch->enumerate_swapchain_images=private_runtime_enumerate;
    dispatch->acquire_swapchain_image=private_runtime_acquire;dispatch->wait_swapchain_image=private_runtime_wait_image;
    dispatch->release_swapchain_image=private_runtime_release;dispatch->get_instance_proc_addr=private_runtime_get_proc;
    state->private_runtime=std::move(transport);state->dispatch=std::move(dispatch);
    // The private endpoint owns application Wait/Begin/End admission. HFW's
    // older inline source-only clock must not bypass that admission and drop
    // EndFrame on a held CPU render identity. After loading, that combination
    // can spin virtual frames forever while starving the physical consumer.
    // Keep native Legacy/AFW-only paths (no installed endpoint) unchanged.
    if(state->luke_fresh_only) {
        state->luke_fresh_only=false;
        xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_filter,
            16,handle_value(state->handle),0,0);
    }
    return S_OK;
}
