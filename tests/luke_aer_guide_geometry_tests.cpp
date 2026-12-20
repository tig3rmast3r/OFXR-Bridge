#include "xrfg/luke_aer_guide_geometry.hpp"
#include <cmath>
#include <iostream>
#include <stdexcept>

static void require(bool value,const char* message) {
    if(!value)throw std::runtime_error(message);
}
int main() {
    try {
        using namespace xrfg;
        for(bool enabled:{false,true})for(bool saved_aer:{false,true}) {
            const bool aer=enabled && saved_aer;
            require(luke_guide_capture_requested(true,aer,D3D12FrameGenerationMode::ofxr,false,false)==!aer,
                "global framegen off must restore OSR guides despite saved AER");
            require(luke_guide_capture_requested(true,aer,D3D12FrameGenerationMode::ofxr,true,false),
                "OSR or Hybrid must retain guide capture across global enable transitions");
        }
        for(auto mode:{D3D12FrameGenerationMode::ofxr,D3D12FrameGenerationMode::fsr3,D3D12FrameGenerationMode::native_dlss}) {
            require(luke_primary_generation_mode(true,true,mode)==mode,"Luke AER must create/reconfigure the selected provider");
            require(luke_primary_generation_mode(true,false,mode)==D3D12FrameGenerationMode::ofxr,"ordinary Luke AFW stays OFXR");
            require(luke_primary_generation_mode(false,false,mode)==mode,"native non-Luke provider remains selected");
        }
        auto input=std::make_shared<DlssMotionVectorSet>();input->eye_count=1;input->resolved_eye=1;
        auto frame=std::make_shared<DlssMotionVectorFrame>();input->eyes[0]=frame;
        frame->stream=7;frame->epoch=3;frame->serial=41;frame->previous_serial=39;frame->publication=93;
        frame->output_width=3856;frame->output_height=3088;
        frame->motion_width=frame->depth_width=1928;frame->motion_height=frame->depth_height=1544;
        frame->camera_matrices_valid=true;
        // Actual failing GTA F8 projection: native3856 versus centered XR3370.
        frame->camera_view_to_clip={.893913209F,0,0,0,0,1.11623359F,0,0,0,0,.00000500002488F,-1,0,0,.0500002503F,0};
        const float native_x=1/.893913209F,native_y=1/1.11623359F;
        DlssEyeView view{-native_x*3370/3856,native_x*3370/3856,native_y,-native_y,0,0,3370,3088};
        auto placed=place_luke_aer_guides(input,{&view,1});
        require(placed && placed!=input && placed->resolved_eye==1,"exact physical eye must survive placement");
        const auto& g=*placed->eyes[0];const auto mr=guide_motion_rect(g),dr=guide_depth_rect(g);
        require(g.stream==7 && g.epoch==3 && g.serial==41 && g.previous_serial==39 && g.publication==93,"placement cannot select a different temporal origin");
        require(g.output_width==3370 && g.output_height==3088 && g.motion_width==1928,"crop metadata keeps complete native texture dimensions");
        require(std::abs(mr[0]-121.5F)<.002F && std::abs(mr[2]-1685)<.002F,"GTA native guides need243 output pixels of left crop");
        require(dr==mr && std::abs(g.scale_x*g.output_width/mr[2]-2)<.001F,"depth and vector magnitudes must share cropped colour mapping");
        // A distinctive edge at native motion x1000 belongs to XR x1757,
        // not x2000. This is the owner's large right-shifted silhouette.
        const float edge=(1000-mr[0])*g.output_width/mr[2];
        require(std::abs(edge-1757)<.01F,"native edge remains shifted right of XR colour");
        require(!fsr_guide_regions(g),"generic FSR fractional crop refusal stays strict");
        auto fsr=fsr_luke_aer_guide_regions(g);
        require(fsr && fsr->motion[0]==122 && fsr->motion[2]==1685 && fsr->depth==fsr->motion,"Luke FSR uses bounded whole-texel crop rather than rejecting every half-texel origin");
        require(!frame->placed && frame->output_width==3856,"placement cannot mutate the full grids used by the N1 composer");
        require(place_luke_aer_guides(placed,{&view,1})==placed,"reusing a placed source cannot crop it twice");
        DlssEyeView equal=view;equal.width=3856;
        require(place_luke_aer_guides(input,{&equal,1})==input,"matching extents preserve existing mapping");
        auto unknown=std::make_shared<DlssMotionVectorFrame>(*frame);unknown->camera_matrices_valid=false;
        auto invalid=std::make_shared<DlssMotionVectorSet>(*input);invalid->eyes[0]=unknown;
        require(!place_luke_aer_guides(invalid,{&view,1}),"unknown crop geometry cannot be guessed from sizes");

        // Spider-Man Remastered's captured square DLSS projection uses down-Y.
        auto spider=std::make_shared<DlssMotionVectorFrame>(*frame);
        spider->output_width=spider->output_height=4480;
        spider->motion_width=spider->motion_height=spider->depth_width=spider->depth_height=2240;
        spider->camera_view_to_clip={
            .869286716F,0,0,0, 0,-.869286716F,0,0, 0,0,-.0000100001F,1, 0,0,.100000992F,0};
        auto spider_input=std::make_shared<DlssMotionVectorSet>(*input);
        spider_input->eyes[0]=spider;
        const DlssEyeView spider_view{-1.150368F,1.150368F,.965689F,-.965689F,0,0,4480,3761};
        require(!place_guide_in_view(*spider,spider_view),"generic projection placement must stay strict");
        const auto spider_placed=place_luke_aer_guides(spider_input,{&spider_view,1});
        require(spider_placed && spider_placed->resolved_eye==1,"down-Y must place the exact eye guide");
        const auto& spider_guide=*spider_placed->eyes[0];
        const auto spider_rect=guide_motion_rect(spider_guide);
        require(spider_guide.camera_view_to_clip==spider->camera_view_to_clip &&
            spider_guide.publication==spider->publication,"placement must preserve camera and identity");
        require(std::abs(spider_rect[0])<.001F && std::abs(spider_rect[2]-2240)<.001F &&
            std::abs(spider_rect[1]-179.804F)<.01F && std::abs(spider_rect[3]-1880.392F)<.02F &&
            guide_depth_rect(spider_guide)==spider_rect,"down-Y eye must use the centered vertical crop");
        require(fsr_luke_aer_guide_regions(spider_guide).has_value(),"down-Y crop must be usable by FSR");
        auto wider=spider_view;wider.tan_right=1.3F;
        require(!place_luke_aer_guides(spider_input,{&wider,1}),"a guide short of coverage must still refuse");

        // Roofpig Horizon Forbidden West (Quest 3 / VDXR, pid42844):
        // 3360x3360 DLSS -> 3077x3360 eye (horizontal-only crop, dy=0),
        // m00=0.8540807 (cot 49.50 deg) and m11=0.8928595 (cot 48.24 deg, 2.17%/edge
        // narrower than Quest 3's +-49.50 deg vertical eye FOV).
        auto hfw=std::make_shared<DlssMotionVectorFrame>(*frame);
        hfw->output_width=3360;hfw->output_height=3360;
        hfw->motion_width=hfw->depth_width=1944;hfw->motion_height=hfw->depth_height=1944;
        hfw->scale_x=-972.F;hfw->scale_y=972.F;
        hfw->camera_view_to_clip={
            0.854080677F,0,0,0, 0,0.892859519F,0,0, 0,0,4.63724e-5F,-1, 0,0,0.190008804F,0};
        auto hfw_input=std::make_shared<DlssMotionVectorSet>(*input);
        hfw_input->eyes[0]=hfw;
        const float q3_tan_h=std::tan(0.820304751F); // 47.00 deg
        const float q3_tan_v=std::tan(0.863937974F); // 49.50 deg
        const DlssEyeView hfw_view{-q3_tan_h,q3_tan_h,q3_tan_v,-q3_tan_v,0,0,3077,3360};
        require(!place_guide_in_view(*hfw,hfw_view,DlssViewAxes::physical),
            "generic place_guide_in_view keeps its strict 1% vertical coverage guard");
        const auto hfw_placed=place_luke_aer_guides(hfw_input,{&hfw_view,1});
        require(hfw_placed && hfw_placed!=hfw_input && hfw_placed->resolved_eye==1,
            "HFW Quest 3 1:1 horizontal-only crop must place guides");
        const auto& hfw_g=*hfw_placed->eyes[0];
        const auto hfw_mr=guide_motion_rect(hfw_g);
        require(hfw_g.output_width==3077 && hfw_g.output_height==3360 &&
            std::abs(hfw_mr[0]-81.77F)<.2F && std::abs(hfw_mr[2]-1780.45F)<.3F &&
            std::abs(hfw_mr[1])<.001F && std::abs(hfw_mr[3]-1944.F)<.001F &&
            guide_depth_rect(hfw_g)==hfw_mr,
            "HFW Quest 3 guides must crop X by camera projection and keep full uncropped Y");
        require(std::abs(hfw_g.scale_x*hfw_g.output_width/hfw_mr[2]+1680.F)<1.F &&
            std::abs(hfw_g.scale_y*hfw_g.output_height/hfw_mr[3]-1680.F)<.01F,
            "HFW Quest 3 motion scales must preserve native 3360/2 pixel gain on both axes");
        const auto hfw_fsr=fsr_luke_aer_guide_regions(hfw_g);
        require(hfw_fsr && hfw_fsr->motion[0]==82 && hfw_fsr->motion[1]==0 &&
            hfw_fsr->motion[2]==1780 && hfw_fsr->motion[3]==1944 && hfw_fsr->depth==hfw_fsr->motion,
            "HFW Quest 3 placed guides must produce valid FSR AER regions");
        require(place_luke_aer_guides(hfw_placed,{&hfw_view,1})==hfw_placed,
            "reusing placed HFW guides must not recrop");

        // HFW 16:9 horizontal-only crop (3840x2160 -> 1978x2160, dy=0) with same m11.
        auto hfw_169=std::make_shared<DlssMotionVectorFrame>(*hfw);
        hfw_169->output_width=3840;hfw_169->output_height=2160;
        hfw_169->motion_width=hfw_169->depth_width=2220;hfw_169->motion_height=hfw_169->depth_height=1248;
        hfw_169->camera_view_to_clip[0]=0.854080677F/(3840.F/2160.F);
        auto hfw_169_input=std::make_shared<DlssMotionVectorSet>(*input);
        hfw_169_input->eyes[0]=hfw_169;
        const DlssEyeView hfw_169_view{-q3_tan_h,q3_tan_h,q3_tan_v,-q3_tan_v,0,0,1978,2160};
        const auto hfw_169_placed=place_luke_aer_guides(hfw_169_input,{&hfw_169_view,1});
        require(hfw_169_placed && std::abs(guide_motion_rect(*hfw_169_placed->eyes[0])[3]-1248.F)<.001F,
            "HFW 16:9 horizontal-only crop must place guides with full uncropped Y");

        // Negative guards: reject >5% uncropped-axis error (under- or over-cover),
        // cropped-axis shortfall, and two-axis extent mismatch.
        auto hfw_too_narrow=std::make_shared<DlssMotionVectorFrame>(*hfw);
        hfw_too_narrow->camera_view_to_clip[5]=1.05F; // ~9% short per edge on Y
        auto hfw_bad_input=std::make_shared<DlssMotionVectorSet>(*input);
        hfw_bad_input->eyes[0]=hfw_too_narrow;
        require(!place_luke_aer_guides(hfw_bad_input,{&hfw_view,1}),
            "uncropped axis >5% short must still refuse");
        auto hfw_shifted=std::make_shared<DlssMotionVectorFrame>(*hfw);
        hfw_shifted->camera_view_to_clip[9]=0.15F; // off-axis Y shift: one edge >5% wider, other short
        hfw_bad_input->eyes[0]=hfw_shifted;
        require(!place_luke_aer_guides(hfw_bad_input,{&hfw_view,1}),
            "off-axis shifted uncropped axis >5% from eye edge must still refuse");
        auto hfw_cropped_short=hfw_view;hfw_cropped_short.tan_right=1.3F;
        require(!place_luke_aer_guides(hfw_input,{&hfw_cropped_short,1}),
            "cropped axis short of coverage must still refuse");
        auto hfw_both_diff=hfw_view;hfw_both_diff.height=3200;
        require(!place_luke_aer_guides(hfw_input,{&hfw_both_diff,1}),
            "two-axis extent mismatch must not relax vertical coverage");
        std::cout<<"Luke AER selected-provider routing and captured GTA, Spider-Man and HFW guide crops PASS\n";return 0;
    }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
