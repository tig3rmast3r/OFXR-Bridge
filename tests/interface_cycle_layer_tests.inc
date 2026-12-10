// Exercise the distributed API hooks and their actual pending-frame ownership.
void interface_cycle_layer_test() {
    const auto original=xrfg::embedded::snapshot().desired;
    auto disabled=original;disabled.enabled=false;
    check(xrfg_fixture::request_control(disabled), "cycle fixture disabled generation");
    auto s=session();s->presenter_active=false;s->graphics_binding=SessionGraphicsBinding::none;
    s->menu_enabled=false;
    std::atomic<std::int64_t> accepted{};
    static std::atomic<std::int64_t>* acceptance;
    acceptance=&accepted;
    s->dispatch->end_frame=+[](XrSession,const XrFrameEndInfo*) -> XrResult {
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
        acceptance->store(xrfg::interface_clock_ns());return XR_SUCCESS;
    };
    s->dispatch->acquire_swapchain_image=+[](XrSwapchain,const XrSwapchainImageAcquireInfo*,std::uint32_t* index) -> XrResult {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));*index=0;return XR_SUCCESS;
    };
    s->dispatch->wait_swapchain_image=+[](XrSwapchain,const XrSwapchainImageWaitInfo*) -> XrResult {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));return XR_SUCCESS;
    };
    s->dispatch->release_swapchain_image=+[](XrSwapchain,const XrSwapchainImageReleaseInfo*) -> XrResult {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));return XR_SUCCESS;
    };
    XrSwapchainCreateInfo creation{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    creation.width=creation.height=32;creation.arraySize=creation.faceCount=creation.mipCount=creation.sampleCount=1;
    auto chain=std::make_shared<SwapchainState>(s,creation);
    chain->handle=reinterpret_cast<XrSwapchain>(0x4650);
    {
        std::scoped_lock lock(g_state_mutex);g_sessions[s->handle]=s;g_swapchains[chain->handle]=chain;
    }
    struct Cleanup {
        std::shared_ptr<SessionState> s;std::shared_ptr<SwapchainState> chain;xrfg::embedded::Settings previous;
        ~Cleanup() {
            xrfg::autonomous::set_interface_visible(xrfg::autonomous::InterfaceSurface::desktop,false);
            static_cast<void>(xrfg_fixture::request_control(previous));
            std::scoped_lock lock(g_state_mutex);g_sessions.erase(s->handle);g_swapchains.erase(chain->handle);
        }
    } cleanup{s,chain,original};
    xrfg::autonomous::set_interface_visible(xrfg::autonomous::InterfaceSurface::desktop,true);
    XrFrameState prediction{XR_TYPE_FRAME_STATE};XrResult waited=XR_ERROR_RUNTIME_FAILURE;
    // A real entry-point lock wait must be inside A, not omitted by a timestamp after locking.
    std::unique_lock hold(s->frame_call_mutex);
    std::atomic<bool> started{};
    std::thread waiting([&]{started=true;waited=layer_wait_frame(s->handle,nullptr,&prediction);});
    while(!started.load())std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));hold.unlock();waiting.join();
    check(XR_SUCCEEDED(waited), "cycle app Wait");
    auto cycle=s->pending_frames.back().interface_cycle;
    check(bool(cycle), "visible Wait owns timing ticket");
    check(XR_SUCCEEDED(layer_begin_frame(s->handle,nullptr)), "cycle app Begin");
    check(s->interface_active_cycle.load()==cycle, "Begin owns its exact Wait ticket");
    std::uint32_t image{};
    check(XR_SUCCEEDED(layer_acquire_swapchain_image(chain->handle,nullptr,&image)), "cycle app Acquire");
    check(XR_SUCCEEDED(layer_wait_swapchain_image(chain->handle,nullptr)), "cycle app image Wait");
    std::this_thread::sleep_for(std::chrono::milliseconds(30)); // actual game production gap
    check(XR_SUCCEEDED(layer_release_swapchain_image(chain->handle,nullptr)), "cycle app Release");
    XrFrameState next{XR_TYPE_FRAME_STATE};
    check(XR_SUCCEEDED(layer_wait_frame(s->handle,nullptr,&next)), "cycle overlapping next Wait");
    auto next_cycle=s->pending_frames.back().interface_cycle;
    check(next_cycle && next_cycle!=cycle && s->interface_active_cycle.load()==cycle, "overlap does not replace active frame");
    auto real=frame(1)->frame;real->info.displayTime=prediction.predictedDisplayTime;
    check(XR_SUCCEEDED(layer_end_frame(s->handle,&real->info)), "cycle real accepted by runtime");
    float ofxr{},total{};
    check(cycle->read(accepted.load(),ofxr,total), "producer return completed same frame");
    check(ofxr>=30 && total>=60 && total-ofxr>=25, "full cycle contains game production plus call blocking including entry lock wait");
    check(!s->interface_active_cycle.load() && s->pending_frames.size()==1 &&
        s->pending_frames.front().interface_cycle==next_cycle, "End consumes old ticket and preserves overlapping next ticket");
    check(!next_cycle->read(accepted.load(),ofxr,total), "unended next frame cannot become previous latency sample");
    check(XR_SUCCEEDED(layer_begin_frame(s->handle,nullptr)), "next cycle Begin");
    real->info.displayTime=next.predictedDisplayTime;
    check(XR_SUCCEEDED(layer_end_frame(s->handle,&real->info)), "next cycle End");
    check(next_cycle->read(accepted.load(),ofxr,total), "next frame completes independently");

    // UEVR's first eye closes the app's original Wait/Begin ticket and opens
    // another for the second eye. Physical acceptance can arrive after either End.
    const auto unavailable=+[](XrInstance,const char*,PFN_xrVoidFunction* out)->XrResult {
        *out=nullptr;return XR_ERROR_FUNCTION_UNSUPPORTED;
    };
    s->fps_overlay=std::make_unique<xrfg::OpenXrFpsOverlay>(s->dispatch->instance,s->handle,0,
        unavailable,s->dispatch->end_frame,nullptr,nullptr,nullptr,xrfg::autonomous::configuration_path());
    s->fps_overlay->set_runtime_acceptance_source([](auto)->std::optional<float>{return {};},false,{},true);
    std::vector<std::shared_ptr<xrfg::InterfaceDeliveryReceipt>> receipts;
    s->fps_overlay->set_private_delivery_end([&](const auto*,const auto& receipt) {
        receipts.push_back(receipt);return XR_SUCCESS;
    });
    s->uevr_afr=std::make_shared<UevrAfrOsrState>();
    auto& afr=*s->uevr_afr;
    afr.layers.emplace_back().type=XR_TYPE_COMPOSITION_LAYER_PROJECTION;
    check(XR_SUCCEEDED(layer_wait_frame(s->handle,nullptr,&prediction)) &&
          XR_SUCCEEDED(layer_begin_frame(s->handle,nullptr)), "UEVR first eye owns app ticket");
    const auto first_eye=s->interface_active_cycle.load();
    afr.active=true;afr.reconstructed_at=GetTickCount64();afr.application_display_time=prediction.predictedDisplayTime;
    uevr_afr_insert_frame(*s,afr);
    const auto second_eye=s->interface_active_cycle.load();
    check(afr.inserted==1 && first_eye && second_eye && first_eye!=second_eye,
        "inserted End opens an independent source ticket for the second eye");
    real->info.displayTime=afr.application_display_time;
    check(XR_SUCCEEDED(layer_end_frame_impl(s->handle,&real->info)), "UEVR second source submitted");
    check(receipts.size()==2 && receipts[0] && receipts[1] && !receipts[0]->synthetic && !receipts[1]->synthetic,
        "each OSR source carries one reference receipt with temporal generation off");
    const auto entered=xrfg::interface_clock_ns();
    check(!first_eye->read_minimum_cycle(entered,total) && !second_eye->read_minimum_cycle(entered,total),
        "private admission alone cannot publish either latency");
    receipts[0]->discarded();
    receipts[1]->completed(true,entered,xrfg::interface_clock_ns(),0);
    check(!first_eye->read_minimum_cycle(entered,total) && second_eye->read(entered,ofxr,total),
        "only the source whose native End completed contributes a cycle");
    std::this_thread::sleep_for(std::chrono::milliseconds(260)); // next telemetry publication
    s->fps_overlay->application_frame(&real->info);
    const auto timing=xrfg::autonomous::snapshot().runtime.telemetry;
    check(timing.ofxr_time_valid && timing.cycle_valid && timing.cycle_estimated_valid &&
        timing.cycle_estimated_source==xrfg::InterfaceSource::native_minimum_cycle_qpc &&
        timing.stages_valid && timing.generation_time_ms==0 && timing.delivery_time_ms>=0 &&
        timing.game_fps>0 && timing.generated_fps==0, "OSR latency uses native delivery without a temporal output");
    s->fps_overlay.reset();s->uevr_afr.reset();

    xrfg::autonomous::set_interface_visible(xrfg::autonomous::InterfaceSurface::desktop,false);
    check(XR_SUCCEEDED(layer_wait_frame(s->handle,nullptr,&prediction)) &&
        !s->pending_frames.back().interface_cycle, "hidden UI creates no cycle allocation");
    check(XR_SUCCEEDED(layer_begin_frame(s->handle,nullptr)), "hidden Begin");
    real->info.displayTime=prediction.predictedDisplayTime;
    check(XR_SUCCEEDED(layer_end_frame(s->handle,&real->info)), "hidden End behavior retained");
    std::cout<<"V465 actual Wait/Begin/Acquire/Wait/Release/End cycle and overlapping identity passed\n";
}
