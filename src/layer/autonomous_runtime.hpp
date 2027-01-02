#pragma once
#include "xrfg/autonomous_control.hpp"
#include "xrfg/uevr_osr.hpp"
#include "xrfg/embedded_control.hpp"
#include "xrfg/foveated_bridge.hpp"
#include "xrfg/neural_rendering.hpp"
#include <mutex>
#include <cstdio>
#include <windows.h>
#include <atomic>
#include "xrfg/native_ingress.hpp"
#include "xrfg/upscaler_observation.hpp"
#include "xrfg/fsr_frame_generation.hpp"
#include "xrfg/bridge_flight_logger.hpp"
#include "xrfg/diagnostic_hotkeys.hpp"
#include "xrfg/luke_vulkan_scope.hpp"
#include "xrfg/dlssg_profile.hpp"
#include "xrfg/d3d12_rife.hpp"
#include "xrfg/d3d12_frame_synthesizer.hpp"

namespace xrfg::autonomous {
inline std::atomic_uint64_t applied_runtime_revision{};
inline std::atomic_bool r19_camera_enabled{};
inline std::atomic_bool synthetic_camera_enabled{true};
inline void apply_toggle_shortcuts(bool log_pressed,bool nr_pressed,bool counter_pressed,
                                   bool framegen_pressed=false) {
    if(!log_pressed && !nr_pressed && !counter_pressed && !framegen_pressed)return;
    const auto base = snapshot().desired;
    auto edited = base;
    if(log_pressed)edited.diagnostics=!base.diagnostics;
    if(nr_pressed)edited.nr_enabled=!base.nr_enabled;
    if(counter_pressed)edited.overlay_enabled=!base.overlay_enabled;
    if(framegen_pressed && !base.afw_only)edited.enabled=!base.enabled;
    request_changes(base, edited);
}
inline void poll_diagnostic_logging_key() {
    static DiagnosticKeyEdge logging,nr,counter,framegen;
    apply_toggle_shortcuts(logging.poll(KeybindAction::logging),nr.poll(KeybindAction::nr),
        counter.poll(KeybindAction::fps_counter),framegen.poll(KeybindAction::framegen));
}
inline void apply_runtime_settings() {
    static std::mutex mutex;
    static std::uint64_t applied{};
    std::scoped_lock lock(mutex);
    if(!initialize_game_configuration())return;
    const auto incoming=snapshot();
    if (applied==incoming.revision) return;
    const auto& s=incoming.desired;
    static const bool independent=s.independent_pacing; // restart-only route selection
    embedded::Settings e{};
    e.ofr=s.ofr_enabled;e.ofr_backend=s.ofr_backend;e.ofr_scale=s.ofr_scale;e.ofr_swap=s.ofr_swap;
    e.independent_pacing=independent;
    e.pacing_buffer=s.pacing_buffer;
    e.pacing_priority=s.pacing_priority;
    e.independent_acquire_fix=s.independent_acquire_fix;
    e.independent_aer_double=independent && s.ofr_enabled && generation_multiplier(s)==4;
    e.pacing_mode=s.pacing_mode;
    e.increase_buffer=s.increase_buffer;
    e.enabled=s.enabled; e.backend=s.backend; e.preset=s.preset; e.scale=s.scale;
    e.backward=s.backward; e.separate_synthesis=s.separate_synthesis; e.lower_vram=s.lower_vram;
    e.motion_vectors=s.motion_vectors; e.frame_generation=s.frame_generation>=3 ? 0 : s.frame_generation;
    e.hybrid=s.frame_generation==3;
    // RIFE's multiplier, or OFXR/Hybrid/Independent DLSS-G's 2X-4X; the layer tells them apart by rife_model.
    auto latched_settings = s;
    latched_settings.independent_pacing = independent;
    e.rife_multiplier=runtime_multiplier(latched_settings);
    const bool auto_eligible=independent && !s.ofr_enabled;
    const bool high_mult_route=!s.ofr_enabled && (optical_multiplier_route(latched_settings) || s.frame_generation==4);
    e.auto_multiplier=auto_eligible && s.auto_multiplier;
    e.auto_allow_1x=e.auto_multiplier && (s.frame_generation==1 || s.auto_allow_1x);
    e.auto_max_multiplier=s.frame_generation==1 ? 2 : std::clamp(s.auto_max_multiplier,2,high_mult_route?6:4);
    set_hybrid_depth_search(s.frame_generation==3 && s.hybrid_depth_search);
    set_hybrid_mouse_cursor_fix(s.frame_generation==3 && s.hybrid_mouse_cursor_fix);
    set_hybrid_mouse_cursor_tuning(
        s.advanced_mode ? s.hybrid_mouse_cursor_sensitivity : 50,
        s.advanced_mode ? s.hybrid_mouse_cursor_max_size : 3,
        s.advanced_mode ? s.hybrid_mouse_cursor_tolerance : 50,
        s.advanced_mode && s.hybrid_mouse_cursor_debug);
    set_hybrid_hud_fix((s.frame_generation==3 || s.frame_generation==4) && s.hybrid_hud_fix);
    set_hybrid_hud_tuning(s.hybrid_hud_strength, s.hybrid_hud_margin);
    e.rife_anti_shimmer=s.frame_generation==4 ? std::clamp(s.rife_anti_shimmer,0,2) : 0;
    set_rife_anti_shimmer(e.rife_anti_shimmer);
    e.rife_model=s.frame_generation==4?s.rife_model:-1;
    e.rife_legacy=s.advanced_mode && s.rife_legacy;
    e.rife_resolution=s.rife_resolution;
    if(e.hybrid) e.backend=s.hybrid_backend; // Hybrid's own engine, independent of OFXR's.
    e.native_scale=static_cast<unsigned>(s.native_scale);
    if(independent && (s.frame_generation==0 || e.hybrid)) {
        e.backend=e.backend==0?0:1;e.rife_multiplier=runtime_multiplier(latched_settings);
        e.lower_vram=e.separate_synthesis=0;
    }
    if (!embedded::request(e)) return;
    embedded::AfwSettings a{};
    // Basic-mode sanitation resets hidden AFW controls; keep this final debug
    // guard for compatibility with older control mappings.
    a.mode=s.afw_mode; a.debug=s.afw_debug&&s.advanced_mode;
    a.clear_before_warping=s.afw_clear_before_warping;
    a.ignore_motion_threshold=s.afw_ignore_motion_threshold;
    a.depth_dilate_mode=s.afw_depth_dilate_mode; a.shading_rate=s.afw_shading_rate;
    a.osr_lower_quality=s.luke_osr_lower_quality;
    a.ofr=s.ofr_enabled;a.ofr_backend=s.ofr_backend;a.ofr_scale=s.ofr_scale;a.ofr_swap=s.ofr_swap;
    a.osr=s.luke_osr; a.osr_cover=s.luke_osr_cover; a.osr_trim=s.luke_osr_trim; a.osr_fill=s.luke_osr_fill;
    if (!embedded::request_afw(a)) return;
    const bool dlssg_auto_triple = e.auto_multiplier && s.frame_generation==2 && e.auto_max_multiplier>=3;
    if (!embedded::set_djules_triple_frame_gen((dlssg_auto_triple || s.triple_frame_gen)&&!s.ofr_enabled)) return;
    if (!embedded::set_djules_prefer_fps(s.prefer_fps || dlssg_auto_triple || s.triple_frame_gen)) return;
    if (!embedded::set_overlay_setting(s.overlay_enabled?s.overlay_position:0)) return;
    if (!embedded::set_logging_setting(s.diagnostics)) return;
    neural_rendering::Settings n{};
    n.enabled=s.nr_enabled; n.before_sr=s.nr_before_sr; n.second_pass=s.nr_second_pass;
    n.inject_point=static_cast<uint32_t>(std::clamp(s.nr_inject_point,0,2));
    n.second_pass_custom=s.nr_second_pass_custom;
    n.pass2_preset=static_cast<uint32_t>(s.nr_pass2_preset);
    n.pass2_style=static_cast<uint32_t>(s.nr_pass2_style);
    n.pass2_intensity=s.nr_pass2_intensity;
    n.pass2_local_structure=s.nr_pass2_local_structure;
    n.pass2_local_tone=s.nr_pass2_local_tone;
    n.global_tone=s.nr_global_tone;
    n.exposure_mode=static_cast<uint32_t>(s.nr_exposure_mode);
    n.intensity=s.nr_intensity; n.preset=s.nr_preset; n.style=s.nr_style;
    n.local_structure=s.nr_local_structure; n.local_tone=s.nr_local_tone;
    n.skin_structure=s.nr_skin_structure; n.auto_mask=s.nr_auto_mask;
    n.transfer_strength=s.nr_transfer_strength; n.colour_strength=s.nr_colour_strength;
    n.max_ratio=s.nr_max_ratio; n.working_scale=s.nr_working_scale;
    n.white_point_scale=s.nr_white_point_scale; n.diagnostic_logging=s.diagnostics;
    // Startup-only: DRED must precede the game's device creation. F9 controls
    // verbose logging independently and must not turn this crash recorder off.
    static const bool crash_debug=GetPrivateProfileIntW(L"tray",L"crash_debug",0,
        global_configuration_path().c_str())!=0;
    n.crash_debug=crash_debug;
    n.debug_view=s.nr_debug_view; n.compare=s.nr_compare;
    n.compare_split=s.nr_compare_split; n.compare_zoom=s.nr_compare_zoom;
    n.compare_swap=s.nr_compare_swap;
    n.foveated_enabled = s.foveated_nr;
    n.foveated_width = s.foveated_center_width;
    n.foveated_height = s.foveated_center_height;
    n.foveated_offset_x = s.foveated_offset_x;
    n.foveated_offset_y = s.foveated_offset_y;
    n.foveated_transition = s.foveated_transition;
    n.foveated_elliptical = s.foveated_elliptical_mask;
    n.foveated_debug_box = s.foveated_debug_box;
    n.foveated_swap_eyes = s.foveated_swap_eyes;
    neural_rendering::configure(n);
    neural_rendering::set_command_list_tracking_enabled(s.nr_enabled || s.foveated_enabled);
    foveated::RuntimeConfig fv{};
    fv.enabled = s.foveated_enabled;
    fv.mode = s.foveated_mode;
    fv.center_width = s.foveated_center_width;
    fv.center_height = s.foveated_center_height;
    fv.offset_x = s.foveated_offset_x;
    fv.offset_y = s.foveated_offset_y;
    fv.transition = s.foveated_transition;
    fv.history_guard = s.foveated_history_guard;
    fv.center_preset = s.foveated_center_preset;
    fv.periphery_preset = s.foveated_periphery_preset;
    fv.periphery_scale = s.foveated_periphery_scale;
    fv.debug_box = s.foveated_debug_box;
    fv.use_optical_center = s.foveated_use_optical_center;
    fv.diagnostics = s.diagnostics;
    fv.gaze_smoothing = s.foveated_gaze_smoothing;
    fv.elliptical_mask = s.foveated_elliptical_mask;
    const bool synthesis_foveated = s.foveated_synthesis &&
        ((s.enabled && s.frame_generation == 3) || (s.afw_mode != 0 && s.luke_osr == 2));
    fv.region_tracking_only = !s.foveated_enabled &&
        ((s.nr_enabled && n.foveated_enabled) || synthesis_foveated);
    fv.swap_eyes = s.foveated_swap_eyes;
    foveated::configure_if_loaded(fv);
    foveated::set_synthesis_enabled(s.foveated_synthesis);
    r19_camera_enabled.store(s.r19_camera,std::memory_order_release);
    synthetic_camera_enabled.store(s.synthetic_camera,std::memory_order_release);
    applied=incoming.revision;
    applied_runtime_revision.store(applied,std::memory_order_release);
}
inline void publish_runtime_status(unsigned native_generated_frames=0,
    GenerationState generation=GenerationState::waiting, HRESULT initialization_result=S_OK,
    bool vulkan_detected=false, std::uint32_t provider_error=0,
    const SwapchainBudgetStatus* swapchains=nullptr,int pacing_mode=-1,bool steamvr=false,bool afw_only=false,
    bool luke_shared=false,bool luke_shared_forced=false,bool vdxr=false,bool legacy_vdxr=true,unsigned eye_long_side=0,bool shared_queue=false,unsigned buffer_capacity=0,unsigned rife_max_multiplier=2,std::uint64_t rife_after_ms=0,std::uint64_t consumer_guides_ms=0,std::uint64_t pacing_expired=0,std::int64_t pacing_allowance_ns=0,unsigned frame_multiplier=2,bool aer_input_warning=false,std::uint32_t uevr_blocker_mask=0,unsigned app_thread_model=0,bool auto_multiplier_active=false,std::uint32_t eye_width=0,std::uint32_t eye_height=0,int luke_render_mode=kLukeRenderModeUnknown) {
    const auto control=embedded::snapshot();
    const auto afw=embedded::afw_snapshot();
    const auto nr=neural_rendering::status();
    RuntimeStatus out{};out.rife_max_multiplier=rife_max_multiplier;
    out.frame_multiplier=std::clamp(frame_multiplier,1U,6U);
    out.auto_multiplier_active=auto_multiplier_active;
    out.aer_input_warning=aer_input_warning;
    out.uevr_blocker_mask=uevr_blocker_mask;
    out.luke_render_mode=luke_render_mode;
    out.app_thread_model=app_thread_model;
    out.dlssg_max_multiplier=native_generated_frames?std::min(native_generated_frames+1,4U):0;
    out.afw_only_session=afw_only;
    out.pacing_mode=afw_only && pacing_mode!=kIndependentPacingMode?kAfwOnlyPacingMode:pacing_mode;out.steamvr_runtime=steamvr;
    out.vdxr_runtime=vdxr;out.vdxr_legacy=legacy_vdxr;
    out.buffer_capacity=buffer_capacity;
    out.pacing_expired=pacing_expired;out.pacing_allowance_ns=pacing_allowance_ns;
    out.eye_long_side=eye_long_side;
    out.eye_width=eye_width;
    out.eye_height=eye_height;
    out.shared_queue=shared_queue;
    out.luke_shared_swapchains=luke_shared;out.luke_shared_swapchains_forced=luke_shared_forced;
    out.dlssg_preset_request=xrfg::standalone::process_dlssg_preset();
    if (swapchains) out.swapchains=*swapchains;
    out.process_id=GetCurrentProcessId();
    out.osr_mode=afw.active_osr_mode;out.osr_lower_quality=afw.active_osr_lower_quality;
    out.afw_shading_rate=afw.active_shading_rate;
    out.applied_revision=applied_runtime_revision.load(std::memory_order_acquire);
    out.sessions=control.sessions; out.ready=control.ready;
    out.pending=control.pending; out.errors=control.errors;
    out.afw_projection_frames=afw.projection_frames; out.afw_ready_frames=afw.ready_frames;
    const auto now=GetTickCount64();
    out.afw_flat_scene=afw.flat_scene;
    if(const auto evidence=std::atomic_load(&embedded::ofr_evidence))out.ofr_evidence=evidence->snapshot();
    const auto ofr_last=out.ofr_evidence.last_output_ms;
    out.ofr_running=afw.desired.ofr && control.desired.enabled && ofr_last && now>=ofr_last && now-ofr_last<1000 &&
        ofr_last>=out.ofr_evidence.last_bypass_ms;
    out.ofr_delivery=embedded::ofr_delivery.load(std::memory_order_relaxed);
    out.independent_aer_double_state=embedded::independent_aer_double_state.load();
    if(afw.desired.ofr && control.desired.enabled && bridge_flight_logger().enabled()) {
        static std::atomic_uint64_t next_aer_report{};auto next=next_aer_report.load();
        if(now>=next && next_aer_report.compare_exchange_strong(next,now+1000))
            bridge_flight_logger().event(BridgeFlightOperation::presenter_transition,9231,
                out.ofr_evidence.outputs,out.ofr_evidence.bypasses,
                (out.ofr_evidence.unknown<<2)|out.ofr_evidence.delivery);
    }
    out.afw_running=!(afw.desired.ofr&&control.desired.enabled) && !afw.flat_scene && afw.desired.mode!=0 && afw.last_success_ms &&
        now>=afw.last_success_ms && now-afw.last_success_ms<2000;
    out.nr_running=nr.running;
    out.nr_model_missing=nr.enabled && nr.model_missing;
    out.nr_post_tonemap_fallback=nr.enabled && nr.post_tonemap_fallback;
    out.logging_active=bridge_flight_logger().enabled();
    out.vulkan_capture_suspended=vulkan_detected && !native_vulkan::luke_vulkan_process();
    out.nr_evaluations=nr.evaluations;
    const auto fv=foveated::query_status_if_loaded();
    out.foveated_layer_loaded=fv.layer_loaded;
    out.foveated_active=fv.active;
    out.foveated_fallback=fv.fallback;
    out.foveated_optical_center_valid=fv.optical_center_valid;
    out.foveated_eye_tracking_supported=fv.eye_tracking_supported;
    out.foveated_eye_tracking_active=fv.eye_tracking_active;
    out.foveated_driver_override=fv.driver_override;
    out.foveated_eye_width=fv.eye_width;
    out.foveated_eye_height=fv.eye_height;
    out.foveated_center_width_px=fv.center_width_px;
    out.foveated_center_height_px=fv.center_height_px;
    out.foveated_periph_width_px=fv.periph_width_px;
    out.foveated_periph_height_px=fv.periph_height_px;
    out.foveated_evaluations=fv.evaluations;
    out.foveated_gpu_timing_valid=fv.gpu_timing_valid;
    out.foveated_baseline_valid=fv.baseline_valid;
    out.foveated_baseline_ms=fv.dlss_baseline_ms;
    out.foveated_dlss_ms=fv.dlss_foveated_ms;
    out.foveated_passes_per_frame=fv.passes_per_frame;
    out.foveated_eval_interval_ms=fv.dlss_eval_interval_ms;
    out.foveated_gaze_u=fv.gaze_u;
    out.foveated_gaze_v=fv.gaze_v;
    snprintf(out.foveated_message,sizeof(out.foveated_message),"%s",fv.message);
    if (nr.enabled && !nr.reason.empty()) snprintf(out.message,sizeof(out.message),"%s",nr.reason.c_str());
    const auto ingress=native_ingress::statistics();
    if(ingress.luke&&(bridge_flight_logger().enabled()||bridge_flight_logger().ram_enabled())) {
        static std::atomic_uint64_t last_camera_report{};auto previous=last_camera_report.load(std::memory_order_relaxed);
        if(now>=previous+1000&&last_camera_report.compare_exchange_strong(previous,now,std::memory_order_relaxed))
            bridge_flight_logger().event(BridgeFlightOperation::luke_afw_stage,
                ingress.camera_rejected&&!ingress.camera_accepted?1:0,1347,ingress.camera_accepted,ingress.camera_rejected);
    }
    out.luke_detected = ingress.luke != 0;
    out.uevr_osr = uevr_osr_attached.load(std::memory_order_acquire);
    out.reframework_osr = reframework_osr_attached.load(std::memory_order_acquire);
    out.vulkan_detected = vulkan_detected || (ingress.luke && native_vulkan::luke_vulkan_process());
    out.provider_error = control.desired.frame_generation == 2 ? provider_error : 0;
    if (ingress.luke && ingress.camera_rejected && !ingress.camera_accepted)
        snprintf(out.message,sizeof(out.message),"Luke: awaiting an exact native camera packet");
    const auto desired=snapshot().desired;
    if(desired.enabled && desired.frame_generation==4 && !afw_only) {
        const auto rife=xrfg::rife_execution_status();
        out.rife_execution_active=rife.active && rife.updated_ms>=rife_after_ms;
        out.rife_optimizing=rife.active && rife.optimizing;
        out.rife_tensorrt=rife.active && rife.tensorrt;
        out.rife_airframe_active=out.rife_execution_active && rife.airframe;
        out.rife_vulkan=rife.active && rife.vulkan;
        out.rife_error=rife.active?rife.error:0U;
        if (out.rife_execution_active) out.rife_compile=rife.compile;
    }
    const auto observed=native_ingress::upscaler_observation();
    const auto guides=dlss_motion_vector_statistics();
    out.upscaler_evaluations=observed.evaluations;
    out.upscaler_motion_inputs=observed.motion_inputs; out.upscaler_depth_inputs=observed.depth_inputs;
    out.upscaler_last_seen_ms=observed.last_seen_ms;
    out.upscaler_motion=observed.motion; out.upscaler_depth=observed.depth;
    out.guide_publications=guides.published; out.guide_matches=guides.matched; out.guide_uses=guides.used;
    out.generation_mode=desired.frame_generation; out.motion_source=control.desired.motion_vectors;
    const bool post_afw = !(afw.desired.ofr && control.desired.enabled) && out.luke_detected && afw.desired.mode != 0;
    if (post_afw && (out.generation_mode == 0 || out.generation_mode == 3))
        out.motion_source = 0; // Complete post-AFW color pair, no native peer-eye guides.
    // UEVR Alternate Framewarp: per-eye guides arrive every other frame, so
    // every pair deliberately runs on optical flow. Not a guide fallback.
    if (guides.status == DlssMotionVectorStatus::half_rate_guides &&
        (out.generation_mode == 0 || out.generation_mode == 3))
        out.motion_source = 0;
    if (!control.desired.enabled) generation=GenerationState::paused;
    const bool consumer_guides=consumer_guides_ms && now>=consumer_guides_ms && now-consumer_guides_ms<2000;
    if ((generation==GenerationState::ready || generation==GenerationState::waiting) &&
        (out.motion_source==1 || out.generation_mode==1 || out.generation_mode==2) &&
        !(generation==GenerationState::ready && (out.generation_mode==2 || consumer_guides))) {
        switch(guides.status) {
        case DlssMotionVectorStatus::waiting_for_dlss: generation=GenerationState::missing_motion; break;
        case DlssMotionVectorStatus::waiting_for_depth: generation=GenerationState::missing_depth; break;
        case DlssMotionVectorStatus::invalid_input: generation=GenerationState::invalid_guides; break;
        case DlssMotionVectorStatus::temporal_mismatch: generation=GenerationState::temporal_mismatch; break;
        case DlssMotionVectorStatus::output_not_direct: generation=GenerationState::output_mismatch; break;
        case DlssMotionVectorStatus::queue_mismatch: generation=GenerationState::queue_mismatch; break;
        case DlssMotionVectorStatus::native_unavailable: if(out.generation_mode==2) generation=GenerationState::unavailable; break;
        case DlssMotionVectorStatus::native_evaluate_failed: if(out.generation_mode==2) generation=GenerationState::dispatch_failed; break;
        case DlssMotionVectorStatus::native_resizing: if(out.generation_mode==2) generation=GenerationState::recovering; break;
        case DlssMotionVectorStatus::multi_frame_unsupported: generation=GenerationState::multi_frame_unsupported; break;
        default: break;
        }
        if(out.generation_mode==1) switch(fsr_frame_generation_statistics().status) {
        case FsrFrameGenerationStatus::runtime_missing: generation=GenerationState::runtime_missing; break;
        case FsrFrameGenerationStatus::initialization_failed: generation=GenerationState::initialization_failed; break;
        case FsrFrameGenerationStatus::dispatch_failed: generation=GenerationState::dispatch_failed; break;
        case FsrFrameGenerationStatus::waiting_for_guides: generation=GenerationState::temporal_mismatch; break;
        case FsrFrameGenerationStatus::stereo_unavailable: generation=GenerationState::invalid_stereo; break;
        case FsrFrameGenerationStatus::stereo_recovering: generation=GenerationState::recovering; break;
        default: break;
        }
    }
    if (out.generation_mode==2 && native_generated_frames==0 &&
        generation!=GenerationState::missing_motion && generation!=GenerationState::missing_depth &&
        generation!=GenerationState::paused && generation!=GenerationState::invalid_stereo)
        generation=GenerationState::unavailable;
    if (generation==GenerationState::ready && out.generation_mode==2 && desired.triple_frame_gen && native_generated_frames<2)
        generation=GenerationState::multi_frame_unsupported;
    if (control.errors) generation=GenerationState::initialization_failed;
    const HRESULT failure=control.errors ? static_cast<HRESULT>(control.last_error) : initialization_result;
    if (control.desired.enabled && FAILED(failure)) {
        generation=out.generation_mode==2 && failure==DXGI_ERROR_UNSUPPORTED
            ? GenerationState::unavailable : GenerationState::initialization_failed;
        snprintf(out.message,sizeof(out.message),"%s initialization failed (0x%08lX). Real-frame bypass; select another generator to retry.",
            out.generation_mode==2 ? "DLSS-G" : out.generation_mode==1 ? "FSR" : "OFXR",static_cast<unsigned long>(failure));
    }
    if(afw_only) {
        generation=GenerationState::paused;out.generation_mode=0;out.motion_source=0;out.provider_error=0;
        char detail[sizeof(out.message)]{};std::copy(std::begin(out.message),std::end(out.message),std::begin(detail));
        snprintf(out.message,sizeof(out.message),"Frame Reconstruction only: direct OpenXR, no frame generation.%s%.120s",detail[0]?" ":"",detail);
    }
    out.generation_state=generation;
    report_runtime(out);
}
}
