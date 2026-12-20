#pragma once
#include "xrfg/d3d12_frame_synthesizer.hpp"
#include "xrfg/dlss_motion_vectors.hpp"
#include "xrfg/fsr_guide_geometry.hpp"
#include <algorithm>
#include <cmath>
#include <span>

namespace xrfg {
// A saved AER preference cannot suppress reconstruction guides while global
// frame generation is off. Callers pass effective AER, not the saved flag.
constexpr bool luke_guide_capture_requested(bool luke,bool aer,
    D3D12FrameGenerationMode mode,bool hybrid,bool game_motion) noexcept {
    return game_motion || mode!=D3D12FrameGenerationMode::ofxr ||
        (aer && hybrid) || (luke && !aer);
}
// AFW's transport/post-reconstruction path remains OFXR. Raw AER framegen
// must instantiate the selected provider, including at initial eye creation.
constexpr D3D12FrameGenerationMode luke_primary_generation_mode(bool luke,bool aer,
    D3D12FrameGenerationMode selected) noexcept {
    return luke && !aer?D3D12FrameGenerationMode::ofxr:selected;
}
// Single-axis uncropped Luke AER placement: when REAL VR crops only one axis
// (e.g. Horizon Forbidden West on Quest 3/VDXR: 3360x3360 DLSS -> 3077x3360
// eye, dy=0) and the game's Streamline projection slightly narrows the
// uncropped axis (m11=0.89286 -> +-48.24 deg vs +-49.50 deg, 2.17% per edge),
// place_guide_in_view's 1% coverage guard refuses the whole eye even though
// the uncropped axis maps 1:1 to all native motion/depth rows. Keep the strict
// 1% projection crop on the cropped axis, require the uncropped exact-extent
// axis to stay within 5% per edge of the eye edges, and map its full native
// motion/depth span.
inline std::shared_ptr<const DlssMotionVectorFrame> place_luke_aer_single_axis_crop(
    const DlssMotionVectorFrame& frame, const DlssEyeView& view) noexcept {
    try {
        const bool same_x = frame.output_x == unsigned(view.x) && frame.output_width == view.width;
        const bool same_y = frame.output_y == unsigned(view.y) && frame.output_height == view.height;
        if (same_x == same_y) return {};
        const DlssViewGeometry g = dlss_view_geometry(frame, DlssViewAxes::physical);
        const double eye_width = static_cast<double>(view.tan_right) - view.tan_left;
        const double eye_height = static_cast<double>(view.tan_up) - view.tan_down;
        if (!g.known || view.x < 0 || view.y < 0 || !view.width || !view.height ||
            !(eye_width > 0.0) || !(eye_height > 0.0) ||
            !frame.motion_width || !frame.motion_height) return {};
        const double x0 = view.x, y0 = view.y;
        const double x1 = x0 + view.width, y1 = y0 + view.height;
        const double left = x0 + (g.tan_left - view.tan_left) / eye_width * view.width;
        const double right = x0 + (g.tan_right - view.tan_left) / eye_width * view.width;
        const double top = y0 + (view.tan_up - g.tan_up) / eye_height * view.height;
        const double bottom = y0 + (view.tan_up - g.tan_down) / eye_height * view.height;
        if (!(right - left > 1.0) || !(bottom - top > 1.0)) return {};
        constexpr double kCroppedCoverTolerance = 0.01;
        constexpr double kUncroppedEdgeTolerance = 0.05;
        if (same_x) {
            const double tol_x = kUncroppedEdgeTolerance * view.width;
            const double slack_y = kCroppedCoverTolerance * view.height;
            if (!(std::fabs(left - x0) <= tol_x) || !(std::fabs(right - x1) <= tol_x) ||
                !(top <= y0 + slack_y) || !(bottom >= y1 - slack_y)) return {};
        } else {
            const double slack_x = kCroppedCoverTolerance * view.width;
            const double tol_y = kUncroppedEdgeTolerance * view.height;
            if (!(left <= x0 + slack_x) || !(right >= x1 - slack_x) ||
                !(std::fabs(top - y0) <= tol_y) || !(std::fabs(bottom - y1) <= tol_y)) return {};
        }
        const double motion_left = frame.motion_x, motion_top = frame.motion_y;
        const double motion_right = motion_left + frame.motion_width;
        const double motion_bottom = motion_top + frame.motion_height;
        double mx0 = motion_left, mx1 = motion_right;
        double my0 = motion_top, my1 = motion_bottom;
        if (!same_x) {
            const double per_x = frame.motion_width / (right - left);
            mx0 = std::clamp(motion_left + (x0 - left) * per_x, motion_left, motion_right);
            mx1 = std::clamp(motion_left + (x1 - left) * per_x, motion_left, motion_right);
        }
        if (!same_y) {
            const double per_y = frame.motion_height / (bottom - top);
            my0 = std::clamp(motion_top + (y0 - top) * per_y, motion_top, motion_bottom);
            my1 = std::clamp(motion_top + (y1 - top) * per_y, motion_top, motion_bottom);
        }
        if (!(mx1 - mx0 > 0.5) || !(my1 - my0 > 0.5)) return {};
        auto placed = std::make_shared<DlssMotionVectorFrame>(frame);
        placed->output_x = static_cast<std::uint32_t>(view.x);
        placed->output_y = static_cast<std::uint32_t>(view.y);
        placed->output_width = view.width;
        placed->output_height = view.height;
        placed->placed = true;
        placed->placed_motion_rect = {
            static_cast<float>(mx0), static_cast<float>(my0),
            static_cast<float>(mx1 - mx0), static_cast<float>(my1 - my0)};
        return placed;
    } catch (...) { return {}; }
}

// An exact colour token establishes production identity, not pixel placement.
// REAL VR can crop the completed SR output before releasing the XR eye. Keep
// the full native grids for N1 composition, then place their sampling windows
// by the native and submitted projections. No texture copy or eye reordering.
inline std::shared_ptr<const DlssMotionVectorSet> place_luke_aer_guides(
    const std::shared_ptr<const DlssMotionVectorSet>& input,
    std::span<const DlssEyeView> views) noexcept {
    try {
        if(!input || input->eye_count!=views.size() || views.empty() ||
            views.size()>kDlssMotionVectorEyeCount)return {};
        std::shared_ptr<DlssMotionVectorSet> output;
        for(std::size_t i=0;i<views.size();++i) {
            const auto& frame=input->eyes[i];const auto& view=views[i];
            if(!frame || view.x<0 || view.y<0 || !view.width || !view.height)return {};
            if(frame->output_x==unsigned(view.x) && frame->output_y==unsigned(view.y) &&
                frame->output_width==view.width && frame->output_height==view.height)continue;
            auto placed=place_guide_in_view(*frame,view,DlssViewAxes::physical);
            if(!placed)placed=place_luke_aer_single_axis_crop(*frame,view);
            if(!placed)return {};
            if(!output)output=std::make_shared<DlssMotionVectorSet>(*input);
            output->eyes[i]=std::move(placed);
        }
        return output?output:input;
    } catch(...) {return {};}
}

// Luke's existing FSR crop already uses whole-texel copies. Retain that policy
// for camera-proven AER windows, rounding at most half a guide texel per value;
// other FSR integrations keep fsr_guide_regions' strict fractional refusal.
inline std::optional<FsrGuideRegions> fsr_luke_aer_guide_regions(
    const DlssMotionVectorFrame& frame) noexcept {
    const auto region=[](const std::array<float,4>& rect,unsigned x,unsigned y,
        unsigned width,unsigned height)->std::optional<std::array<unsigned,4>> {
        std::array<unsigned,4> result{};
        for(unsigned i=0;i<4;++i) {
            const double v=std::round(double(rect[i]));
            if(!std::isfinite(v) || v<0 || v>UINT32_MAX)return {};
            result[i]=unsigned(v);
        }
        if(!result[2] || !result[3] || result[0]<x || result[1]<y ||
            std::uint64_t(result[0])+result[2]>std::uint64_t(x)+width ||
            std::uint64_t(result[1])+result[3]>std::uint64_t(y)+height)return {};
        return result;
    };
    auto m=region(guide_motion_rect(frame),frame.motion_x,frame.motion_y,frame.motion_width,frame.motion_height);
    auto d=region(guide_depth_rect(frame),frame.depth_x,frame.depth_y,frame.depth_width,frame.depth_height);
    if(!m || !d)return {};
    return FsrGuideRegions{*m,*d};
}
} // namespace xrfg
