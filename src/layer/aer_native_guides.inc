// Included after the release-history origin probe. Session-owned, so an idle
// or destroyed session cannot retain guides in a process-global source cache.
struct AerNativeGuideCache {
    struct Eye {
        std::weak_ptr<SwapchainState> source;
        std::weak_ptr<xrfg::D3D12SwapchainHistory> history;
        xrfg::D3D12HistoryCaptureTicket capture{};
        std::uint32_t token{};
        HRESULT marker_result{E_PENDING};
        bool attempted{}, epoch_rejected{}, interval_refused{};
        xrfg::EyeIdentitySource identity_source{};
        std::shared_ptr<const xrfg::DlssMotionVectorSet> guides;

        bool observe(const std::shared_ptr<SwapchainState>& chain,
            const std::shared_ptr<xrfg::D3D12SwapchainHistory>& owner,
            const xrfg::D3D12HistoryCaptureTicket& value) noexcept {
            if(source.lock()==chain && history.lock()==owner && capture.serial==value.serial &&
                capture.fence_value==value.fence_value && capture.slot==value.slot &&
                capture.source_index==value.source_index)return false;
            source=chain;history=owner;capture=value;token=0;attempted=false;
            marker_result=E_PENDING;identity_source={};
            epoch_rejected=false;interval_refused=false;guides.reset();return true;
        }
    };
    std::array<Eye,2> eyes;
    xrfg::AerMotionInterval interval;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> read_queue;
    xrfg::LukeColorOriginReadReceipt pending;
    unsigned pending_mask{};
    bool poisoned{};
    std::uint64_t queue_retry_after{};
    std::uint64_t next_guide_report{};
    ~AerNativeGuideCache() {
        pending={};
        xrfg::retire_luke_color_origin_reader(read_queue.Get());
    }
};

bool aer_native_guides_requested(const SessionState& state) noexcept {
    return state.menu_enabled && state.nvidia_options.ofr && state.luke_afw_enabled &&
        ((state.nvidia_options.rife_model<0 &&
         (state.frame_generation_mode==xrfg::D3D12FrameGenerationMode::fsr3 ||
          state.frame_generation_mode==xrfg::D3D12FrameGenerationMode::native_dlss ||
          state.hybrid_requested)) ||
         state.rife_guided_mv);
}

bool aer_native_same_eye_history(const xrfg::DlssMotionVectorFrame& frame,
    bool outlaws_public_history = false) noexcept {
    const auto& previous=frame.previous_same_guide;
    const bool same =
        frame.stream && frame.epoch && frame.serial && frame.previous_serial && previous &&
        previous->stream==frame.stream && previous->epoch==frame.epoch &&
        previous->serial==frame.previous_serial && previous->serial<frame.serial;
    if(!same)return false;
    if(frame.raw_motion_native_span==2)return frame.raw_motion_native_span_confirmed;
    // An original N1 field must traverse the exact intervening publication.
    // Merely accepting its same-eye key would feed opposite-eye motion to FG.
    const auto& middle=frame.previous_opposite_guide;
    if(frame.raw_motion_native_span!=1 || !middle || middle->raw_motion_native_span!=1)return false;
    const bool confirmed=frame.raw_motion_native_span_confirmed && middle->raw_motion_native_span_confirmed;
    if(confirmed && frame.luke_interleaved_history &&
        xrfg::luke_interleaved_history_matches(xrfg::dlss_native_camera_history(frame),
            xrfg::dlss_native_camera_history(*middle),xrfg::dlss_native_camera_history(*previous)))
        return true;
    // Matched Outlaws captures measured N-1 in the original public RR field.
    // Apply that measurement to the exact logical production chain for AER.
    const auto production=frame.native_production_sequence;
    const bool outlaws_confirmed=outlaws_public_history && production>=3 &&
        middle->native_production_sequence==production-1 &&
        previous->native_production_sequence==production-2;
    return (confirmed || outlaws_confirmed) &&
        middle->stream==frame.stream && middle->epoch==frame.epoch &&
        middle->serial==previous->serial+1 && frame.serial==middle->serial+1 &&
        middle->publication==previous->publication+1 && frame.publication==middle->publication+1;
}

// The marker reader already owns its allocator/readback and refuses reuse
// before its exact previous fence. Omit unchanged peers rather than probing a
// held image on every presentation. A timeout retains that receipt; no further
// read is admitted while its GPU copy is in flight.
HRESULT read_aer_luke_capture_origins(ID3D12CommandQueue* queue,
    const std::array<LukeOriginHistoryProbe,2>& inputs,unsigned mask,
    std::array<std::uint32_t,2>& tokens,std::array<HRESULT,2>& results,
    xrfg::LukeColorOriginReadReceipt& receipt,bool& poisoned,
    unsigned* acquired_out = nullptr) noexcept {
    if(acquired_out)*acquired_out=0;
    std::array<xrfg::D3D12HistoryConsumerLease,2> leases{};
    std::array<Microsoft::WRL::ComPtr<ID3D12Resource>,2> colors;
    std::array<Microsoft::WRL::ComPtr<ID3D12Fence>,2> producers;
    unsigned acquired{};
    unsigned busy{};
    const auto cancel=[&] {
        for(unsigned eye=0;eye<2;++eye)if(acquired&(1U<<eye))
            inputs[eye].history->cancel_consumer(leases[eye]);
    };
    if(!queue)return E_POINTER;
    for(unsigned eye=0;eye<2;++eye)if(mask&(1U<<eye)) {
        if(!inputs[eye].history){cancel();return E_POINTER;}
        const auto hr=inputs[eye].history->acquire_consumer(inputs[eye].capture,&leases[eye],
            colors[eye].GetAddressOf(),producers[eye].GetAddressOf());
        // A held AER eye may already be leased by synthesis; skip it without
        // blocking the fresh peer eye's origin read or interval observation.
        if(hr==HRESULT_FROM_WIN32(ERROR_BUSY)){busy|=1U<<eye;continue;}
        if(FAILED(hr)){cancel();return hr;}
        acquired|=1U<<eye;
        const auto wait=queue->Wait(producers[eye].Get(),inputs[eye].capture.fence_value);
        if(FAILED(wait)){cancel();return wait;}
    }
    if(!acquired)return busy?HRESULT_FROM_WIN32(ERROR_BUSY):S_OK;
    const auto hr=xrfg::read_luke_color_origin_pair(queue,{colors[0].Get(),colors[1].Get()},
        tokens,results,D3D12_RESOURCE_STATE_COMMON,32,nullptr,&receipt);
    if(receipt.fence && receipt.value) {
        for(unsigned eye=0;eye<2;++eye)if(acquired&(1U<<eye))
            if(FAILED(inputs[eye].history->retire_consumer(leases[eye],receipt.fence.Get(),receipt.value)))poisoned=true;
    } else if(!receipt.submitted)cancel();
    else poisoned=true; // Retain the leases until teardown, never free submitted reads.
    if(acquired_out)*acquired_out=acquired;
    return poisoned?E_FAIL:hr;
}

// S_OK: exact guides attached (or this route does not consume them).
// S_FALSE: unavailable/unsupported; keep the real input. Failure: poisoned GPU
// transport, which the caller must propagate rather than recycling its leases.
HRESULT refresh_aer_native_guides(const std::shared_ptr<SessionState>& session,
    const ProjectionSnapshot& snapshot,std::span<const ProjectionResourceMapping> mappings) noexcept {
    if(!session || !aer_native_guides_requested(*session))return S_OK;
    std::array<std::shared_ptr<SwapchainState>,2> chains;
    const auto clear=[&] {
        for(const auto& chain:chains)if(chain) {
            std::scoped_lock lock(chain->mutex);chain->last_released_motion_vectors.reset();
        }
    };
    try {
        // No size/parity/latest fallback for packed or ambiguous projections.
        const auto scene=ofr_scene_projection(snapshot,mappings);
        if(mappings.size()!=2 || !scene)return S_FALSE;
        std::array<LukeOriginHistoryProbe,2> inputs;
        for(const auto& mapping:mappings) {
            if(mapping.views.size()!=1 || mapping.views[0].projection_index!=*scene || mapping.views[0].view_index>1) {
                clear();return S_FALSE;
            }
            const auto eye=unsigned(mapping.views[0].view_index);
            const auto chain=find_swapchain(mapping.application_swapchain);
            if(!chain || chain->session!=session || chains[eye]){clear();return S_FALSE;}
            chains[eye]=chain;
            const auto& view=snapshot.layers[*scene].views[eye];
            if(view.subImage.swapchain!=mapping.application_swapchain || view.subImage.imageArrayIndex ||
                chain->create_info.arraySize!=1){clear();return S_FALSE;}
            const auto recorded=std::find_if(snapshot.capture_order.begin(),snapshot.capture_order.end(),
                [&](const auto& capture){return capture.swapchain==mapping.application_swapchain;});
            if(recorded==snapshot.capture_order.end()){clear();return S_FALSE;}
            {
                std::scoped_lock lock(chain->mutex);
                const auto history=recorded->history.lock();
                const auto capture=chain->last_released_capture;
                if(!history || history!=chain->d3d12_history || !capture || !recorded->serial ||
                    capture->serial!=recorded->serial || capture->fence_value!=recorded->fence_value ||
                    !chain->last_released_index || capture->source_index!=*chain->last_released_index) {
                    chain->last_released_motion_vectors.reset();
                } else inputs[eye]={history,*capture};
            }
            if(!inputs[eye].history){clear();return S_FALSE;}
        }
        if(!chains[0] || !chains[1] || chains[0]==chains[1]){clear();return S_FALSE;}
        if(!session->aer_native_guide_cache)session->aer_native_guide_cache=std::make_shared<AerNativeGuideCache>();
        auto& cache=*session->aer_native_guide_cache;
        if(cache.poisoned){clear();return E_FAIL;}
        if(!cache.read_queue) {
            if(GetTickCount64()<cache.queue_retry_after){clear();return S_FALSE;}
            // Reading on the ingress queue put the CPU's marker wait behind
            // unrelated interop/guide waits. Only the exact pinned capture
            // fences precede this reader; synthesis waits its own guide receipts.
            D3D12_COMMAND_QUEUE_DESC description{};description.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;
            const auto hr=session->d3d12_device->CreateCommandQueue(&description,IID_PPV_ARGS(&cache.read_queue));
            if(FAILED(hr)) {
                const auto removed=session->d3d12_device->GetDeviceRemovedReason();
                xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage,
                    hr,1440,static_cast<std::uint32_t>(removed),inputs[0].capture.serial);
                cache.queue_retry_after=GetTickCount64()+1000;
                clear();return FAILED(removed)?removed:S_FALSE;
            }
            cache.read_queue->SetName(L"OFXR AER exact colour origins");
        }
        if(cache.pending.fence && cache.pending.value) {
            const auto completed=cache.pending.fence->GetCompletedValue();
            if(completed==UINT64_MAX){cache.poisoned=true;clear();return DXGI_ERROR_DEVICE_REMOVED;}
            if(completed<cache.pending.value){clear();return S_FALSE;}
            std::array<std::uint32_t,2> tokens{};
            std::array<HRESULT,2> results{};
            if(cache.pending.pending && SUCCEEDED(xrfg::poll_luke_color_origin_pair(cache.pending,tokens,results)))
                for(unsigned eye=0;eye<2;++eye)if(cache.pending_mask&(1U<<eye)) {
                    cache.eyes[eye].attempted=true;
                    cache.eyes[eye].token=SUCCEEDED(results[eye])?tokens[eye]:0;
                    cache.eyes[eye].marker_result=results[eye];
                }
            cache.pending={};cache.pending_mask=0;
        }
        unsigned read_mask{};
        std::array<std::shared_ptr<const xrfg::DlssMotionVectorFrame>, 2> metadata;
        const auto has_same_eye_history = [&](const xrfg::DlssMotionVectorFrame& frame) {
            return aer_native_same_eye_history(frame, session->luke_outlaws_preframe);
        };
        const auto resolve_metadata = [&](unsigned eye, EyeMetadataLookup lookup) {
            auto candidate = resolve_eye_metadata(*chains[eye], inputs[eye].capture, eye,
                cache.read_queue.Get(), session->d3d12_device.Get(), lookup);
            if (candidate && candidate->publication && candidate->motion_vectors && candidate->depth &&
                has_same_eye_history(*candidate)) metadata[eye] = std::move(candidate);
        };
        for(unsigned eye=0;eye<2;++eye) {
            auto& item=cache.eyes[eye];
            if(item.observe(chains[eye],inputs[eye].history,inputs[eye].capture)) {
                std::scoped_lock lock(chains[eye]->mutex);chains[eye]->last_released_motion_vectors.reset();
            }
            if (item.guides || item.epoch_rejected || item.interval_refused || item.attempted) continue;
            resolve_metadata(eye, EyeMetadataLookup::release_identity_only);
            if (!metadata[eye]&&!xrfg::native_ingress::daysgone_camera_process()) read_mask |= 1U << eye;
        }
        if(read_mask) {
            std::array<std::uint32_t,2> tokens{};
            std::array<HRESULT,2> results{E_PENDING,E_PENDING};
            xrfg::LukeColorOriginReadReceipt receipt;
            unsigned acquired_mask{};
            const auto hr=read_aer_luke_capture_origins(cache.read_queue.Get(),inputs,read_mask,
                tokens,results,receipt,cache.poisoned,&acquired_mask);
            if(cache.poisoned){clear();return E_FAIL;}
            if(FAILED(hr)) {
                if(receipt.submitted || (receipt.fence && receipt.value)) {
                    // Keep exact source leases retired by the submitted copy fence.
                    // Poll this exact readback on completion, never copy again
                    // and silently replace the source that timed out.
                    cache.pending=std::move(receipt);cache.pending_mask=acquired_mask;clear();return S_FALSE;
                }
                // No GPU readback was submitted (for example, a held eye is
                // currently leased by synthesis and returned ERROR_BUSY). Fall
                // through so an unleased fresh peer eye still resolves metadata
                // and updates AerMotionInterval instead of deadlocking.
            } else {
                for(unsigned eye=0;eye<2;++eye)if(acquired_mask&(1U<<eye)) {
                    auto& item=cache.eyes[eye];item.attempted=true;
                    item.token=SUCCEEDED(results[eye])?tokens[eye]:0;
                    item.marker_result=results[eye];
                }
            }
        }
        bool complete=true;
        for(unsigned eye=0;eye<2;++eye) {
            auto& item=cache.eyes[eye];
            if (item.attempted)
                compare_eye_metadata_to_marker(*chains[eye], inputs[eye].capture, eye, item.token);
            if(item.guides && item.guides->eyes[0] && xrfg::luke_native_stream_reset(
                item.guides->eyes[0]->stream,item.guides->eyes[0]->epoch,session->d3d12_device.Get())) {
                item.guides.reset();item.epoch_rejected=true;
            }
            // Inferred render IDs can lag the pixels. Keep their guide
            // waits behind the marker copy and use them for recovery.
            if (!item.guides && !item.epoch_rejected && !item.interval_refused && !metadata[eye])
                resolve_metadata(eye, EyeMetadataLookup::any);
            if (!item.guides && !item.interval_refused && (item.token || metadata[eye] ||
                    item.marker_result == HRESULT_FROM_WIN32(ERROR_INVALID_DATA)) && !item.epoch_rejected) {
                xrfg::EyeIdentitySource identity_source{};
                auto frame = select_luke_eye_guide(*chains[eye], inputs[eye].capture, eye,
                    std::move(metadata[eye]), item.attempted, item.token, item.marker_result,
                    cache.read_queue.Get(), session->d3d12_device.Get(), &identity_source);
                const bool same_eye_history=frame && has_same_eye_history(*frame);
                if(GetTickCount64()>=cache.next_guide_report && !same_eye_history) {
                    cache.next_guide_report=GetTickCount64()+1000;
                    const auto& previous=frame?frame->previous_same_guide:nullptr;
                    const auto& middle=frame?frame->previous_opposite_guide:nullptr;
                    auto& log=xrfg::bridge_flight_logger();
                    // Identity receipts only: no admission, queue or wait change.
                    const unsigned flags=(frame?1U:0U)|(previous?2U:0U)|(middle?4U:0U)|
                        (frame&&frame->raw_motion_native_span_confirmed?8U:0U)|
                        (frame&&frame->raw_motion_variable_interval?16U:0U)|
                        (frame&&frame->luke_interleaved_history?32U:0U);
                    log.event(xrfg::BridgeFlightOperation::luke_afw_stage,eye,1442,item.token,flags);
                    if(frame) {
                        log.event(xrfg::BridgeFlightOperation::luke_afw_stage,frame->raw_motion_native_span,1443,
                            frame->serial,frame->previous_serial);
                        log.event(xrfg::BridgeFlightOperation::luke_afw_stage,eye,1444,frame->stream,frame->epoch);
                        log.event(xrfg::BridgeFlightOperation::luke_afw_stage,eye,1445,
                            previous?previous->stream:0,previous?previous->epoch:0);
                        log.event(xrfg::BridgeFlightOperation::luke_afw_stage,eye,1446,
                            middle?middle->stream:0,middle?middle->epoch:0);
                        log.event(xrfg::BridgeFlightOperation::luke_afw_stage,eye,1447,
                            previous?previous->serial:0,middle?middle->serial:0);
                        log.event(xrfg::BridgeFlightOperation::luke_afw_stage,eye,1448,
                            frame->publication,previous?previous->publication:0);
                        log.event(xrfg::BridgeFlightOperation::luke_afw_stage,
                            middle?middle->raw_motion_native_span:0,1449,middle?middle->publication:0,
                            middle&&middle->raw_motion_native_span_confirmed?1:0);
                    }
                }
                if(frame && frame->color_origin_token && frame->publication &&
                    frame->motion_vectors && frame->depth && same_eye_history) {
                    if(frame->raw_motion_variable_interval) {
                        const auto refuse=[&] {std::scoped_lock lock(chains[eye]->mutex);
                            chains[eye]->last_released_motion_vectors.reset();complete=false;};
                        const auto& mapping=*std::find_if(mappings.begin(),mappings.end(),[&](const auto& m){
                            return m.views[0].view_index==eye;});
                        const auto views=build_reprojection_views(snapshot,mapping);
                        if(!views||views->size()!=1){refuse();continue;}
                        const auto& v=views->front();const auto& f=v.fov;
                        const auto rect=v.image_rect;
                        const xrfg::DlssEyeView view{std::tan(f.angle_left),std::tan(f.angle_right),std::tan(f.angle_up),
                            std::tan(f.angle_down),int(rect.offset_x),int(rect.offset_y),rect.width,rect.height};
                        auto placed=xrfg::place_guide_in_view(*frame,view,xrfg::DlssViewAxes::physical);
                        if(!placed){refuse();continue;}
                        xrfg::D3D12HistoryConsumerLease lease;Microsoft::WRL::ComPtr<ID3D12Resource> color;
                        Microsoft::WRL::ComPtr<ID3D12Fence> producer,retired;std::uint64_t value{};
                        auto hr=inputs[eye].history->acquire_consumer(inputs[eye].capture,&lease,
                            color.GetAddressOf(),producer.GetAddressOf(),cache.read_queue.Get());
                        if(FAILED(hr)){refuse();continue;}
                        hr=cache.read_queue->Wait(producer.Get(),inputs[eye].capture.fence_value);
                        xrfg::AerMotionInterval::Result interval;
                        if(SUCCEEDED(hr))hr=cache.interval.observe(session->d3d12_device.Get(),cache.read_queue.Get(),eye,
                            color.Get(),*frame,*placed,interval,retired.GetAddressOf(),&value,
                            handle_value(chains[eye]->handle),inputs[eye].capture.serial);
                        if(retired&&value) {
                            if(FAILED(inputs[eye].history->retire_consumer(lease,retired.Get(),value)))cache.poisoned=true;
                        }else inputs[eye].history->cancel_consumer(lease);
                        if(cache.poisoned){clear();return E_FAIL;}
                        const auto removed=session->d3d12_device->GetDeviceRemovedReason();
                        if(FAILED(removed)){clear();return removed;}
                        xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage,
                            SUCCEEDED(hr)?interval.interval:hr,1450,frame->publication,
                            (std::uint64_t(interval.one)<<32)|interval.two);
                        if(interval.patch_attempted)xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage,
                            (interval.corroboration_age||interval.camera_interval)?0:interval.interval,1451,frame->publication,
                            (std::uint64_t(interval.patch_one)<<32)|interval.patch_two);
                        if (interval.corroboration_age)
                            xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage,
                                interval.interval,1452,frame->publication,interval.corroboration_age);
                        if (interval.camera_attempted)
                            xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage,
                                interval.camera_interval,1453,frame->publication,
                                (std::uint64_t(interval.camera_one)<<32)|interval.camera_two);
                        if(FAILED(hr)||!interval.interval||(interval.interval==1&&interval.middle_interval!=1)){
                            if(SUCCEEDED(hr))item.interval_refused=true;
                            refuse();continue;
                        }
                        auto classified=std::make_shared<xrfg::DlssMotionVectorFrame>(*frame);
                        classified->raw_motion_native_span=interval.interval;
                        classified->raw_motion_native_span_confirmed=true;frame=std::move(classified);
                    }
                    if(frame->raw_motion_native_span==1) {
                        auto composed=std::make_shared<xrfg::DlssMotionVectorFrame>(*frame);
                        composed->raw_motion_native_span_confirmed=true;
                        composed->bridge=frame->previous_opposite_guide;
                        frame=std::move(composed);
                    }
                    auto guides=std::make_shared<xrfg::DlssMotionVectorSet>();
                    guides->eye_count=1;guides->resolved_eye=int(eye);guides->eyes[0]=frame;
                    item.guides=std::move(guides);
                    item.identity_source=identity_source;
                }
            }
            std::scoped_lock lock(chains[eye]->mutex);
            const auto current=chains[eye]->last_released_capture;
            const bool same=current && current->serial==item.capture.serial &&
                current->fence_value==item.capture.fence_value && chains[eye]->d3d12_history==item.history.lock();
            chains[eye]->last_released_motion_vectors=same?item.guides:nullptr;
            complete=complete && same && item.guides!=nullptr;
        }
        if (complete) {
            if (session->fps_overlay)
                session->fps_overlay->record_eye_identity(cache.eyes[0].identity_source | cache.eyes[1].identity_source);
            const auto& left = *cache.eyes[0].guides->eyes[0];
            const auto& right = *cache.eyes[1].guides->eyes[0];
            if (left.stream == right.stream) {
                if (left.epoch == right.epoch)
                    xrfg::retire_consumed_luke_guides(left.serial < right.serial ? left : right);
            } else {
                xrfg::retire_consumed_luke_guides(left);
                xrfg::retire_consumed_luke_guides(right);
            }
        }
        return complete?S_OK:S_FALSE;
    } catch(...) {clear();return S_FALSE;}
}
