#include "xrfg/elliott_meter.hpp"
#include "xrfg/fps_overlay_model.hpp"
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <cmath>
#include <windows.h>
#include <algorithm>
using namespace xrfg;
void check(bool v,const char* s){if(!v)throw std::runtime_error(s);}
int main(int argc,char** argv){try{
    FlipGesture flip;
    check(grip_upside_down({0,0,1,0})&&!grip_upside_down({}),"upside down gesture");
    check(!flip.observe(0,true,false)&&!flip.observe(249'999'999,true,false),"no wrist flash");
    check(flip.observe(250'000'000,true,false)&&flip.hand()==0,"left flip opens after delay");
    check(flip.observe(260'000'000,true,true)&&flip.hand()==0,"stable hand while both flipped");
    check(flip.observe(270'000'000,false,true)&&flip.hand()==1,"other flipped hand takes panel");
    check(flip.observe(280'000'000,false,false)&&flip.observe(779'999'999,false,false),"hide delay");
    check(!flip.observe(780'000'000,false,false),"upright hides panel");
    const auto pose=panel_pose_on_grip({{0,0,1,0},{1,2,3}},.2F);
    check(std::abs(pose.position.y-2.15F)<1e-5F,"upstream grip clearance");
    check(parse_overlay_position("elliott_controller")==FpsOverlayPosition::elliott_controller&&
        std::string(overlay_position_name(FpsOverlayPosition::elliott_bottom))=="elliott_bottom","new persistent modes");
    check(autonomous::sanitize([]{autonomous::Settings s;s.overlay_position=6;return s;}()).overlay_position==6,"mode6 retained");
    autonomous::Snapshot s;s.connected=true;s.desired.enabled=true;s.runtime.sessions=1;s.runtime.ready=1;
    s.runtime.generation_state=autonomous::GenerationState::ready;
    auto& m=s.runtime.telemetry;m.updated_ms=1000;m.rates_valid=true;
    m.output_source=InterfaceSource::steamvr_delivery;m.output_fps=90;m.game_fps=45;m.generated_fps=45;m.display_hz=90;
    m.ofxr_time_ms=9;m.cycle_length_ms=17;m.cycle_estimated_ms=28.1F;
    m.ofxr_time_valid=m.cycle_valid=m.cycle_estimated_valid=true;
    m.game_time_ms=9;m.generation_time_ms=5;m.delivery_time_ms=14.1F;m.stages_valid=true;m.game_time_valid=true;
    unsigned rows{};auto pixels=rasterize_elliott_meter(s,1000,false,false,&rows);
    auto gpu_sample=s;gpu_sample.runtime.gpu_usage={1000,81,true};
    gpu_sample.runtime.video_memory={1000,60,100,40,20,10,123,true,true};
    auto gpu_pixels=rasterize_elliott_meter(gpu_sample,1000,false,false);
    check(gpu_pixels!=pixels,"GPU and VRAM telemetry are drawn in the meter header");
    gpu_sample.runtime.cpu_usage={1000,37,true};
    auto cpu_pixels=rasterize_elliott_meter(gpu_sample,1000,false,false);
    check(cpu_pixels!=gpu_pixels,"CPU percentage is drawn in the shared bottom/controller meter raster");
    check(std::equal(gpu_pixels.begin()+1024*50,gpu_pixels.end(),cpu_pixels.begin()+1024*50),
        "CPU header does not move or cover FPS, timing or status rows");
    auto cpu_other=gpu_sample;cpu_other.runtime.cpu_usage.percent=82;
    check(rasterize_elliott_meter(cpu_other,1000,false,false)!=cpu_pixels,"changing CPU percentage updates meter pixels");
    auto cpu_unavailable=gpu_sample;cpu_unavailable.runtime.cpu_usage.valid=false;
    check(rasterize_elliott_meter(gpu_sample,4000,false,false)==rasterize_elliott_meter(cpu_unavailable,4000,false,false),
        "stale CPU percentage renders the unavailable label");
    check(std::equal(pixels.begin()+1024*50,pixels.end(),gpu_pixels.begin()+1024*50),
        "adjacent GPU label does not move or cover the existing metric rows");
    check(pixels.size()==1024*512&&rows>250&&rows<=512,"two metric rows and diagnostics fit");
    check(pixels[0]==0&&pixels[100*1024+30]!=0,"rounded upstream canvas");
    for(int stage=0;stage<3;++stage) {
        auto changed=s;auto& v=changed.runtime.telemetry;
        if(stage==0)v.ofxr_time_ms=65;
        if(stage==1)v.cycle_length_ms=65;
        if(stage==2)v.cycle_estimated_ms=65;
        check(rasterize_elliott_meter(changed,1000,false,false)!=pixels,"each of the three corrected timing counters is drawn");
    }
    auto stale=rasterize_elliott_meter(s,4000,false,false);
    check(stale!=pixels,"stale metrics show unavailable");
    auto bench=s;bench.runtime.process_id=7;auto& b=bench.benchmark;
    b.game_pid=7;b.count=51;b.index=0;b.phase=autonomous::BenchmarkPhase::applying;
    check(elliott_benchmark_text(bench,1000)=="Test 1/51 | applying settings","applying settings has progress without a fictitious countdown");
    b.phase=autonomous::BenchmarkPhase::running;b.started_ms=1000;
    check(elliott_benchmark_text(bench,2000)=="Test 1/51 | settling | 9.0s left","settling countdown uses the 10s trial duration");
    check(elliott_benchmark_text(bench,3500)=="Test 1/51 | measuring | 7.5s left","measuring phase starts exactly at 2.5 seconds");
    check(elliott_benchmark_text(bench,11500)=="Test 1/51 | measuring | 0.0s left","late controller never produces negative remaining time");
    unsigned bench_rows{};auto bench_pixels=rasterize_elliott_meter(bench,1000,false,false,&bench_rows);
    check(bench_rows>rows && bench_rows<=512 && bench_pixels!=pixels,"benchmark progress adds a visible row inside the existing surface");
    b.index=64;b.count=65;
    check(elliott_benchmark_text(bench,3500)=="Test 65/65 | measuring | 7.5s left","full matrix index64 is displayed as test65");
    b.phase=autonomous::BenchmarkPhase::complete;bench.desired.afw_only=true;
    check(elliott_benchmark_text(bench,3500)=="Tests complete","Stereo game never shows Frame Reconstruction only restart warning");
    bench.runtime.luke_detected=true;
    check(elliott_benchmark_text(bench,3500)=="Tests complete | restart game: Frame Reconstruction only","OSR-only restart warning remains visible when reconstruction source is attached");
    bench.runtime.luke_detected=false;
    b.phase=autonomous::BenchmarkPhase::stopped;
    check(elliott_benchmark_text(bench,3500).empty(),"Stop removes the progress row");
    b.phase=autonomous::BenchmarkPhase::running;b.game_pid=8;
    check(elliott_benchmark_text(bench,3500).empty(),"another game cannot show stale benchmark progress");
    bench.desired.afw_only=false;b.game_pid=7;b.index=0;b.count=51;
    auto active=s;
    const auto now=GetTickCount64();
    active.runtime.telemetry.updated_ms=active.runtime.heartbeat_ms=now;
    active.runtime.applied_revision=active.revision;
    active.runtime.telemetry.generating=true;
    active.desired.afw_mode=3; // Non-Luke default selection must not be an error.
    const unsigned green=0xff8ee05c, red=0xff6262ff;
    const auto good=rasterize_elliott_meter(active,now,false,false);
    const auto count=[](const auto& p,unsigned color){return std::count(p.begin(),p.end(),color);};
    const auto count_top=[](const auto& p,unsigned color){return std::count(p.begin(),p.begin()+std::min<std::size_t>(p.size(),1024*206),color);};
    check(count(good,green)>100 && count(good,red)==0,"working OFXR label and counters must be green");
    auto aer=active;aer.desired.ofr_enabled=true;aer.desired.backend=2;
    check(!autonomous::interface_aer_active(aer,now),"enabled checkbox and ordinary FPS cannot prove AER reconstruction");
    check(autonomous::interface_aer_text(aer,now).find("NO CONFIRMED OUTPUT")!=std::string::npos,"missing proof is explicit");
    check(count_top(rasterize_elliott_meter(aer,now,false,false),red)>0,"ordinary generation cannot keep AER meter all green");
    auto& proof=aer.runtime.ofr_evidence;proof.outputs=12;proof.last_output_ms=now;aer.runtime.ofr_delivery=2;
    check(autonomous::interface_aer_active(aer,now),"fresh confirmed AER output activates the status");
    check(autonomous::interface_aer_source_text(aer).find("phase assumed")!=std::string::npos,"paired releases cannot certify AER input");
    check(count_top(rasterize_elliott_meter(aer,now,false,false),red)==0,"confirmed AER restores healthy metrics");
    auto with_identity = aer;
    with_identity.runtime.ofr_delivery = 1;
    with_identity.runtime.telemetry.eye_identity_source = EyeIdentitySource::metadata;
    const auto metadata = rasterize_elliott_meter(with_identity, now, false, false);
    with_identity.runtime.telemetry.eye_identity_source = EyeIdentitySource::pixel_markers;
    const auto markers = rasterize_elliott_meter(with_identity, now, false, false);
    check(metadata != markers && autonomous::interface_aer_source_text(with_identity) == "Input: alternating releases" &&
        autonomous::interface_eye_identity_text(with_identity, now) == "Frame identity: Pixel markers" &&
        autonomous::interface_eye_identity_text(with_identity, now + 2000).empty(),
        "the meter reports fresh identity separately from release cadence");
    for(bool uevr:{false,true}) {
        auto priority=aer;
        priority.desired.luke_osr=2;
        priority.runtime.luke_detected=!uevr;priority.runtime.uevr_osr=uevr;
        priority.runtime.afw_running=false;
        priority.runtime.motion_source=1;
        priority.runtime.generation_state=autonomous::GenerationState::missing_motion;
        check(autonomous::interface_state_text(priority)=="AER Nvidia OFA" &&
            autonomous::interface_generation_active(priority),"confirmed AER supersedes legacy fallback status");
        check(autonomous::interface_reconstruction_text(priority,now)=="OSR/AFW off, using AER Frame Gen" &&
            count_top(rasterize_elliott_meter(priority,now,false,false),red)==0,
            "saved Luke/UEVR OSR is bypassed without making confirmed AER red");
        auto failed=priority;failed.runtime.provider_error=5;
        check(autonomous::interface_state_text(failed)=="AER Nvidia OFA: Error" &&
            count_top(rasterize_elliott_meter(failed,now,false,false),red)>0,"AER provider errors stay visible");
        auto bypass=priority;bypass.runtime.ofr_evidence.last_bypass_ms=now+1;
        check(count_top(rasterize_elliott_meter(bypass,now+1,false,false),red)>0,"AER bypass remains red with saved OSR");
        auto restored=priority;restored.desired.ofr_enabled=false;
        check(autonomous::interface_reconstruction_text(restored,now)=="OSR: Off" &&
            count_top(rasterize_elliott_meter(restored,now,false,false),red)>0,
            "turning AER off restores the saved OSR readiness requirement");
        priority.runtime.afw_running=true;priority.runtime.pacing_mode=autonomous::kAfwOnlyPacingMode;
        check(!autonomous::interface_afw_only_active(priority,now) &&
            autonomous::interface_state_text(priority)=="AER Nvidia OFA","old AFW-only activity cannot override AER");
    }
    for(int mode=0;mode<=4;++mode) {
        auto labelled=aer;labelled.desired.frame_generation=mode;labelled.runtime.generation_mode=mode;
        constexpr std::string_view labels[]={"AER Nvidia OFA","AER FSR","AER DLSS-G","AER Hybrid","AER RIFE"};
        check(autonomous::interface_state_text(labelled)==labels[mode] && autonomous::interface_generation_active(labelled),
            "AER retains active generator identity and confirmed-output state");
        labelled.runtime.ofr_evidence={};
        check(autonomous::interface_state_text(labelled).starts_with(labels[mode]) &&
            autonomous::interface_state_text(labelled).ends_with(": Waiting") && !autonomous::interface_generation_active(labelled),
            "AER waiting retains generator identity without claiming activity");
    }
    check(!autonomous::interface_aer_active(aer,now+1000),"AER proof expires independently of ordinary generator FPS");
    proof.last_bypass_ms=now+1;proof.bypasses=1;
    check(!autonomous::interface_aer_active(aer,now+1) && autonomous::interface_aer_text(aer,now+1).find("BYPASS")!=std::string::npos,"later bypass supersedes successful history");
    aer.desired.enabled=false;
    check(autonomous::interface_aer_text(aer,now).find("framegen off")!=std::string::npos,"disabled generation overrides old receipts");
    aer.desired.ofr_enabled=false;
    check(autonomous::interface_aer_text(aer,now)=="AER: Off","normal framegen explicitly reports AER off");
    auto optimizing=active;optimizing.desired.frame_generation=4;
    optimizing.runtime.generation_mode=4;optimizing.runtime.rife_optimizing=true;
    constexpr unsigned yellow=0xff48c0ff;
    check(autonomous::interface_state_text(optimizing)=="Optimizing, please wait",
        "RIFE optimization uses the exact shared desktop/headset status");
    const auto optimizing_pixels=rasterize_elliott_meter(optimizing,now,false,false);
    check(count(optimizing_pixels,yellow)>100 && count(optimizing_pixels,green)>100,
        "optimization warning does not turn healthy fallback frame counters red");
    auto building=optimizing;
    building.runtime.rife_compile={125,420,RifeCompilePhase::building};
    check(autonomous::interface_status_text(building,false).find("RIFE building engine 2:05 / 7:00")!=std::string::npos,
        "meter details report the actual compiler phase and elapsed time");
    check(rasterize_elliott_meter(building,now,false,false)!=optimizing_pixels,
        "compiler progress is drawn in the Elliott meter");
    building.runtime.rife_optimizing=false;
    check(autonomous::interface_status_text(building,false).find("7:00")==std::string::npos,
        "completed optimization does not show stale progress");
    auto warming=optimizing;warming.runtime.ready=0;
    warming.runtime.generation_state=autonomous::GenerationState::waiting;
    warming.runtime.telemetry={};
    check(autonomous::interface_state_text(warming)=="Optimizing, please wait" &&
        count(rasterize_elliott_meter(warming,now,false,false),yellow)>100,
        "optimization remains visible before any ready frame or valid FPS exists");
    auto optimization_paused=optimizing;
    optimization_paused.runtime.generation_state=autonomous::GenerationState::paused;
    check(autonomous::interface_state_text(optimization_paused)=="Paused" &&
        count(rasterize_elliott_meter(optimization_paused,now,false,false),yellow)==0,
        "Pause takes priority over an in-progress optimization receipt");
    auto optimization_pending=optimizing;optimization_pending.runtime.pending=1;
    check(autonomous::interface_state_text(optimization_pending)=="Applying settings" &&
        count(rasterize_elliott_meter(optimization_pending,now,false,false),yellow)==0,
        "pending settings keep their normal header while an engine compiles");
    auto optimized=optimizing;optimized.runtime.rife_optimizing=false;
    auto failed=optimized;failed.runtime.rife_error=1;failed.runtime.rife_execution_active=true;
    check(autonomous::interface_state_text(failed)=="RIFE optimization error" &&
        autonomous::interface_status_text(failed).find("timed out")!=std::string::npos,
        "failed compilation reports its cause instead of silently labelling Torch healthy");
    const auto failed_pixels=rasterize_elliott_meter(failed,now,false,false);
    check(count_top(failed_pixels,red)>100 && count_top(failed_pixels,green)==0,
        "RIFE timeout turns the meter header and counters red even while fallback generates");
    auto failed_other=failed;failed_other.desired.frame_generation=0;
    check(count_top(rasterize_elliott_meter(failed_other,now,false,false),red)==0,
        "old RIFE failure cannot turn another route red");
    check(autonomous::interface_state_text(optimized)!="Optimizing, please wait" &&
        count(rasterize_elliott_meter(optimized,now,false,false),yellow)==0,
        "completed optimization restores the normal framework header");
    auto other_route=optimizing;other_route.desired.frame_generation=0;
    other_route.runtime.generation_mode=0;
    check(autonomous::interface_state_text(other_route)!="Optimizing, please wait" &&
        count(rasterize_elliott_meter(other_route,now,false,false),yellow)==0,
        "a stale RIFE optimization receipt cannot label another route");
    auto optimization_disabled=optimizing;optimization_disabled.desired.enabled=false;
    check(autonomous::interface_state_text(optimization_disabled)!="Optimizing, please wait" &&
        count(rasterize_elliott_meter(optimization_disabled,now,false,false),yellow)==0,
        "disabling frame generation clears the optimization header");
    auto optimization_disconnected=optimizing;optimization_disconnected.connected=false;
    check(autonomous::interface_state_text(optimization_disconnected)!="Optimizing, please wait" &&
        count(rasterize_elliott_meter(optimization_disconnected,now,false,false),yellow)==0,
        "a disconnected runtime cannot keep an optimization header visible");
    check(autonomous::interface_status_text(active).find("OSR: Off")!=std::string::npos,
        "default OSR outside Luke must be not applicable");
    auto idle=active;idle.runtime.telemetry.generating=false;
    check(count(rasterize_elliott_meter(idle,now,false,false),red)>100,"non-generating meter red");
    {
        auto hybrid_fb=active;
        hybrid_fb.desired.frame_generation=3;
        hybrid_fb.runtime.generation_mode=3;
        hybrid_fb.runtime.motion_source=1;
        hybrid_fb.runtime.generation_state=autonomous::GenerationState::missing_motion;
        hybrid_fb.runtime.frame_multiplier=2;
        check(autonomous::interface_state_text(hybrid_fb)=="Fallback",
            "Hybrid without vectors reports Fallback status");
        const auto fb_pixels=rasterize_elliott_meter(hybrid_fb,now,false,false);
        const auto count_header=[](const auto& p,unsigned color){return std::count(p.begin(),p.begin()+1024*50,color);};
        const auto count_numbers=[](const auto& p,unsigned color){return std::count(p.begin()+1024*50,p.begin()+1024*206,color);};
        const auto count_bottom=[](const auto& p,unsigned color){return std::count(p.begin()+1024*206,p.end(),color);};
        check(count_numbers(fb_pixels,green)>100 && count_top(fb_pixels,red)==0,
            "Hybrid fallback keeps FPS and timing numbers green");
        check(count_header(fb_pixels,yellow)>50 && count_header(fb_pixels,red)==0,
            "Hybrid fallback header status is orange/warn");
        check(count_bottom(fb_pixels,yellow)>50 && count_bottom(fb_pixels,red)==0,
            "Hybrid fallback displays an orange missing-vectors warning line");
        auto hybrid_fb_idle=hybrid_fb;hybrid_fb_idle.runtime.telemetry.generating=false;
        check(count_numbers(rasterize_elliott_meter(hybrid_fb_idle,now,false,false),red)>100,
            "non-generating Hybrid fallback turns red");
        auto hybrid_fb_nr_wait=hybrid_fb;hybrid_fb_nr_wait.desired.nr_enabled=true;hybrid_fb_nr_wait.runtime.nr_running=false;
        check(count_numbers(rasterize_elliott_meter(hybrid_fb_nr_wait,now,false,false),red)>100,
            "Hybrid fallback still respects required optional stage readiness");
        auto aer_hybrid_fb=aer;
        aer_hybrid_fb.desired.ofr_enabled=true;aer_hybrid_fb.desired.enabled=true;
        aer_hybrid_fb.desired.frame_generation=3;aer_hybrid_fb.runtime.generation_mode=3;
        aer_hybrid_fb.runtime.motion_source=1;
        aer_hybrid_fb.runtime.generation_state=autonomous::GenerationState::missing_motion;
        aer_hybrid_fb.runtime.ofr_evidence.outputs=12;aer_hybrid_fb.runtime.ofr_evidence.last_output_ms=now;
        aer_hybrid_fb.runtime.ofr_evidence.last_bypass_ms=0;
        const auto aer_fb_pixels=rasterize_elliott_meter(aer_hybrid_fb,now,false,false);
        check(count_numbers(aer_fb_pixels,green)>100 && count_top(aer_fb_pixels,red)==0 &&
            count_header(aer_fb_pixels,yellow)>50 && count_bottom(aer_fb_pixels,yellow)>50,
            "AER Hybrid fallback keeps numbers green with orange header and warning");
    }
    auto disabled=active;disabled.desired.enabled=false;
    check(count_top(rasterize_elliott_meter(disabled,now,false,false),green)==0,"disabled generation header not green; valid reconstruction state is independent");
    auto neural=active;neural.desired.nr_enabled=true;
    check(count(rasterize_elliott_meter(neural,now,false,false),red)>100,"Neural on but idle red");
    const auto neural_idle_red=count(rasterize_elliott_meter(neural,now,false,false),red);
    auto no_model=neural;no_model.runtime.nr_model_missing=true;
    const auto no_model_meter=rasterize_elliott_meter(no_model,now,false,false);
    check(autonomous::interface_status_text(no_model).find("Neural Render: Model missing")!=std::string::npos,
        "a missing NR model is named in the status");
    check(count(no_model_meter,red)>0 && count_top(no_model_meter,red)==0 &&
        count_top(no_model_meter,green)==neural_idle_red,"a missing NR model is one red line, the numbers keep their colour");
    neural.runtime.nr_running=1;
    check(count(rasterize_elliott_meter(neural,now,false,false),red)==0,"active Neural green");
    auto luke=active;luke.runtime.luke_detected=1;
    check(count(rasterize_elliott_meter(luke,now,false,false),red)>100,"requested Luke AFW idle red");
    luke.runtime.afw_running=1;
    check(count(rasterize_elliott_meter(luke,now,false,false),red)==0,"active Luke AFW green");
    auto afw_only=luke;afw_only.desired.enabled=false;afw_only.desired.luke_osr=0;
    afw_only.runtime.telemetry.generating=false;afw_only.runtime.generation_state=autonomous::GenerationState::paused;
    afw_only.runtime.provider_error=5; // a disabled OFXR failure is irrelevant to AFW
    check(autonomous::interface_state_text(afw_only)=="AFW" &&
        !autonomous::interface_generation_active(afw_only),"AFW-only label identifies actual work without claiming OFXR generation");
    check(count(rasterize_elliott_meter(afw_only,now,false,false),green)>100 &&
        count(rasterize_elliott_meter(afw_only,now,false,false),red)==0,"AFW alone is green even when OFXR is disabled/paused");
    auto osr_only=afw_only;osr_only.desired.luke_osr=2;
    check(autonomous::interface_state_text(osr_only)=="OSR" && !autonomous::interface_generation_active(osr_only) &&
        count(rasterize_elliott_meter(osr_only,now,false,false),green)>100,
        "OSR-only reconstruction is active without claiming OFXR frame generation");
    auto fov_only=active;fov_only.desired.enabled=false;fov_only.desired.afw_mode=0;fov_only.desired.foveated_enabled=true;
    fov_only.runtime.telemetry.generating=false;fov_only.runtime.generation_state=autonomous::GenerationState::paused;
    fov_only.runtime.foveated_layer_loaded=true;fov_only.runtime.foveated_active=true;fov_only.runtime.foveated_fallback=false;
    check(autonomous::interface_state_text(fov_only)=="Foveated DLSS" && !autonomous::interface_generation_active(fov_only),
        "Foveated-only label identifies standalone Foveated DLSS when frame generation is off");
    check(count_top(rasterize_elliott_meter(fov_only,now,false,false),green)>100 &&
        count_top(rasterize_elliott_meter(fov_only,now,false,false),red)==0,
        "Foveated DLSS alone is green even when frame generation is off");
    afw_only.desired.enabled=true;afw_only.runtime.pacing_mode=autonomous::kAfwOnlyPacingMode;
    check(count(rasterize_elliott_meter(afw_only,now,false,false),red)==0,"startup AFW-only bypass is also green");
    afw_only.runtime.afw_running=false;
    check(count_top(rasterize_elliott_meter(afw_only,now,false,false),green)==0,"idle AFW-only never falsely reports green");
    afw_only.runtime.afw_running=true;
    check(count_top(rasterize_elliott_meter(afw_only,now+2100,false,false),green)==0,"stale AFW-only receipt never reports green");
    luke.desired.afw_mode=0;luke.runtime.afw_running=0;
    check(count(rasterize_elliott_meter(luke,now,false,false),red)==0,"AFW off neutral");
    check(count_top(rasterize_elliott_meter(active,now+2100,false,false),green)==0,"stale meter not green");
    for(int source=0;source<3;++source) {
        auto source_state=active;source_state.desired.afw_mode=source?3:0;source_state.desired.luke_osr=2;
        source_state.runtime.luke_detected=source==1;source_state.runtime.afw_running=true;
        const auto frame=rasterize_elliott_meter(source_state,now,false,false);
        const auto first=frame.begin()+1024*214,last=frame.begin()+1024*236;
        check(std::count(first,last,green)>10,"Off, Luke Ross and Other source rows are all green");
    }
    check(rasterize_elliott_meter(s,1000,false,true)!=pixels,"UNORM linear palette conversion");
    check(rasterize_elliott_meter(s,1000,true,false)!=pixels,"BGRA channels supported");
    {
        auto with_res=s;
        check(autonomous::interface_resolution_text(with_res).empty(),"missing eye extent hides resolution line");
        with_res.runtime.eye_width=3840;with_res.runtime.eye_height=3600;
        check(autonomous::interface_resolution_text(with_res)=="3840x3600 / eye","per-eye resolution formatting");
        unsigned res_rows{};
        const auto res_pixels=rasterize_elliott_meter(with_res,1000,false,false,&res_rows);
        check(res_rows==rows+22 && res_pixels!=pixels,"per-eye resolution adds one diagnostic row to the wide meter");
        auto res_changed=with_res;res_changed.runtime.eye_width=2880;res_changed.runtime.eye_height=2700;
        check(rasterize_elliott_meter(res_changed,1000,false,false)!=res_pixels,"changing per-eye resolution updates wide meter pixels");
        with_res.connected=false;
        check(autonomous::interface_resolution_text(with_res).empty(),"disconnected snapshot hides resolution line");
    }
    {
        const auto count_header=[](const auto& p,unsigned color){return std::count(p.begin(),p.begin()+1024*50,color);};
        const auto count_numbers=[](const auto& p,unsigned color){return std::count(p.begin()+1024*50,p.begin()+1024*206,color);};
        const auto count_bottom=[](const auto& p,unsigned color){return std::count(p.begin()+1024*206,p.end(),color);};
        auto luke_aer=aer;
        luke_aer.desired.enabled=true;luke_aer.desired.ofr_enabled=true;luke_aer.desired.afw_mode=3;
        luke_aer.runtime.luke_detected=true;luke_aer.runtime.luke_render_mode=1; // 1/2 rate
        luke_aer.runtime.ofr_evidence.outputs=12;luke_aer.runtime.ofr_evidence.last_output_ms=now;
        luke_aer.runtime.ofr_evidence.last_bypass_ms=0;
        const auto aer_warn=rasterize_elliott_meter(luke_aer,now,false,false);
        check(count_header(aer_warn,yellow)>50 && count_header(aer_warn,green)==0 &&
            count_numbers(aer_warn,yellow)>100 && count_numbers(aer_warn,green)==0 &&
            count_bottom(aer_warn,yellow)>200 && count_bottom(aer_warn,green)==0,
            "Luke non-Legacy AER turns the entire overlay orange with an orange warning banner under AER Frame Gen");
        auto luke_osr=luke_aer;
        luke_osr.desired.ofr_enabled=false;luke_osr.desired.afw_mode=3;luke_osr.runtime.afw_running=true;
        const auto osr_warn=rasterize_elliott_meter(luke_osr,now,false,false);
        check(count_header(osr_warn,yellow)>50 && count_header(osr_warn,green)==0 &&
            count_numbers(osr_warn,yellow)>100 && count_numbers(osr_warn,green)==0 &&
            count_bottom(osr_warn,yellow)>200 && count_bottom(osr_warn,green)==0,
            "Luke non-Legacy AER turns the entire overlay orange with an orange warning banner under OSR");
        luke_aer.runtime.luke_render_mode=autonomous::kLukeRenderModeLegacyAer;
        const auto aer_ok=rasterize_elliott_meter(luke_aer,now,false,false);
        check(count_header(aer_ok,green)>50 && count_numbers(aer_ok,green)>100 && count_top(aer_ok,yellow)==0,
            "Legacy AER restores the green overlay");
        auto luke_stereo=active;
        luke_stereo.desired.ofr_enabled=false;luke_stereo.desired.afw_mode=0;
        luke_stereo.runtime.luke_detected=true;luke_stereo.runtime.luke_render_mode=1;
        const auto stereo_ok=rasterize_elliott_meter(luke_stereo,now,false,false);
        check(count_numbers(stereo_ok,green)>100 && count(stereo_ok,yellow)==0,
            "Luke non-Legacy AER does not warn when both AER Frame Gen and OSR are off");
    }
    if(argc>1){auto preview=rasterize_elliott_meter(gpu_sample,1000,false,false,&bench_rows);
        std::ofstream out(argv[1],std::ios::binary);out<<"P6\n1024 "<<bench_rows<<"\n255\n";
        for(unsigned i=0;i<1024*bench_rows;++i){char rgb[]{char(preview[i]),char(preview[i]>>8),char(preview[i]>>16)};out.write(rgb,3);}}
    std::cout<<"Meter supplied metrics, palette, persistence, gesture and placement passed\n";return 0;
}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}}
