#include "xrfg/reframework_afr_osr.hpp"
#include "xrfg/foveated_bridge.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace {

int g_failures = 0;

void check(bool condition, const char* message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        ++g_failures;
    }
}

bool near_f(float a, float b, float eps = 1e-4F) {
    return std::isfinite(a) && std::isfinite(b) && std::abs(a - b) <= eps;
}

void test_config_parsing() {
    const auto stock_on = xrfg::parse_reframework_config(
        "\xEF\xBB\xBF# REFramework config\r\n"
        "VR_AlternateFrameRendering = true\r\n"
        "VR_AsyncRendering_V3=false\r\n"
        "VR_WorldScale=1.05\r\n");
    check(stock_on.valid, "stock_on valid");
    check(stock_on.has_use_afr && stock_on.use_afr, "stock_on use_afr true");
    check(stock_on.has_async_rendering && !stock_on.async_rendering, "stock_on async false");
    check(near_f(stock_on.world_scale, 1.05F), "stock_on world_scale parsed");
    check(!stock_on.has_pd_rendering_technique, "stock_on no PD key");

    const auto stock_off = xrfg::parse_reframework_config(
        "VR_AlternateFrameRendering=false\n"
        "VR_WorldScale=999.0\n");
    check(stock_off.valid && stock_off.has_use_afr && !stock_off.use_afr, "stock_off use_afr false");
    check(near_f(stock_off.world_scale, 1.0F), "out-of-range world_scale falls back to 1.0");

    const auto pd_seq = xrfg::parse_reframework_config(
        "VR_RenderingTechnique_V2=0\n"
        "VR_AsyncRendering_V3=false\n");
    check(pd_seq.valid && !pd_seq.has_use_afr, "pd_seq has no stock AFR key");
    check(pd_seq.has_pd_rendering_technique && pd_seq.pd_rendering_technique == 0, "pd_seq technique 0");

    const auto pd_afw = xrfg::parse_reframework_config("VR_RenderingTechnique_V2=1\n");
    check(pd_afw.has_pd_rendering_technique && pd_afw.pd_rendering_technique == 1, "pd_afw technique 1");

    // User switched from PureDark back to stock REFramework without wiping re2_fw_config.txt.
    const auto switched_back = xrfg::parse_reframework_config(
        "VR_RenderingTechnique_V2=0\n"
        "VR_AlternateFrameRendering=true\n");
    check(switched_back.has_use_afr && switched_back.use_afr, "switched_back reads stock AFR");

    // Off-reason gating.
    check(xrfg::reframework_afr_off_reasons(true, stock_on, false, true) == 0u,
        "stock AFR on + layout + no PD => active (0)");
    check(xrfg::reframework_afr_off_reasons(false, stock_on, false, true) == 1u,
        "session unwanted => bit 1");
    check(xrfg::reframework_afr_off_reasons(true, xrfg::ReFrameworkConfig{}, false, true) == (2u | 4u),
        "missing config => bits 2|4");
    check(xrfg::reframework_afr_off_reasons(true, stock_off, false, true) == 4u,
        "Use AFR false => bit 4");
    check(xrfg::reframework_afr_off_reasons(true, pd_seq, false, true) == (4u | 8u),
        "PureDark config without Use AFR => bits 4|8");
    check(xrfg::reframework_afr_off_reasons(true, stock_on, true, true) == 8u,
        "PDAFWPlugin.dll loaded blocks even with Use AFR=true => bit 8");
    check(xrfg::reframework_afr_off_reasons(true, switched_back, false, true) == 0u,
        "switched back to stock without PDAFWPlugin.dll => active (0)");
    check(xrfg::reframework_afr_off_reasons(true, stock_on, false, false) == 16u,
        "missing layout => bit 16");

    // AER Eye-0 frame split eligibility (same gating as OSR, driven by aer_mode_wanted).
    check(xrfg::reframework_aer_split_eligible(true, stock_on, false, true),
        "stock AFR + AER wanted + valid layout => AER split eligible");
    check(!xrfg::reframework_aer_split_eligible(false, stock_on, false, true),
        "AER not wanted => AER split ineligible");
    check(!xrfg::reframework_aer_split_eligible(true, stock_off, false, true),
        "Use AFR false => AER split ineligible");
    check(!xrfg::reframework_aer_split_eligible(true, pd_seq, false, true),
        "PureDark-only config => AER split ineligible");
    check(!xrfg::reframework_aer_split_eligible(true, stock_on, true, true),
        "PDAFWPlugin.dll loaded => AER split ineligible");
    check(!xrfg::reframework_aer_split_eligible(true, stock_on, false, false),
        "missing layout => AER split ineligible");
}

void test_projection_and_stereo_math() {
    const auto finite_proj = xrfg::reframework_projection_tangents(
        -0.9F, 0.8F, 0.85F, -0.85F, 0.1F, 3000.0F);
    const auto depth_at = [](const xrfg::UevrMatrix& m, float z) {
        return (z * m[10] + m[14]) / (z * m[11] + m[15]);
    };
    check(near_f(depth_at(finite_proj, 0.1F), 1.0F, 1e-5F), "finite reversed-Z near == 1");
    check(near_f(depth_at(finite_proj, 3000.0F), 0.0F, 1e-5F), "finite reversed-Z far == 0");
    check(near_f(depth_at(finite_proj, 10.0F), 0.1F * 2990.0F / (10.0F * 2999.9F), 1e-5F),
        "finite reversed-Z mid depth exact");

    xrfg::UevrMatrix inv{};
    check(xrfg::uevr_invert(finite_proj, inv), "finite projection invertible");
    const auto id = xrfg::uevr_multiply(finite_proj, inv);
    check(near_f(id[0], 1.0F) && near_f(id[5], 1.0F) && near_f(id[10], 1.0F) && near_f(id[15], 1.0F),
        "finite projection inverse identity diagonal");

    const auto inf_proj = xrfg::reframework_projection_tangents(-0.9F, 0.8F, 0.85F, -0.85F, 0.1F, 0.0F);
    const auto uevr_proj = xrfg::uevr_projection_tangents(-0.9F, 0.8F, 0.85F, -0.85F, 0.1F);
    for (int i = 0; i < 16; ++i) check(near_f(inf_proj[i], uevr_proj[i], 1e-6F), "infinite matches uevr_projection_tangents");

    // Metre-scale stereo eye-to-eye baseline (64 mm IPD).
    xrfg::UevrXrPose left{{0, 0, 0, 1}, {-0.032F, 1.6F, 0.0F}};
    xrfg::UevrXrPose right{{0, 0, 0, 1}, {+0.032F, 1.6F, 0.0F}};
    const auto l2r = xrfg::uevr_eye_to_eye(left, right, xrfg::kReFrameworkUnitsPerMetre);
    const auto r2l = xrfg::uevr_eye_to_eye(right, left, xrfg::kReFrameworkUnitsPerMetre);
    check(near_f(l2r[12], +0.064F, 1e-5F), "left->right baseline +0.064 m");
    check(near_f(r2l[12], -0.064F, 1e-5F), "right->left baseline -0.064 m");

    // World basis from Streamline camera constants.
    const auto v2w = xrfg::reframework_view_to_world_from_basis(
        {1, 0, 0}, {0, 1, 0}, {0, 0, -1}, {10.5F, 2.0F, -5.0F}, {10.0, 2.0, -5.0});
    check(v2w.has_value(), "orthonormal basis accepted");
    if (v2w) {
        check(near_f((*v2w)[12], 0.5F) && near_f((*v2w)[13], 0.0F) && near_f((*v2w)[14], 0.0F),
            "floating origin subtracted");
        const auto dv = xrfg::uevr_multiply(l2r, *v2w);
        const float baseline_right =
            (dv[12] - (*v2w)[12]) * (*v2w)[0] +
            (dv[13] - (*v2w)[13]) * (*v2w)[1] +
            (dv[14] - (*v2w)[14]) * (*v2w)[2];
        check(near_f(baseline_right, +0.064F, 1e-5F), "world-space baseline_right == +0.064 m");
    }

    // Degenerate / non-finite basis rejected.
    check(!xrfg::reframework_view_to_world_from_basis(
        {1, 0, 0}, {1, 0, 0}, {0, 0, 1}, {0, 0, 0}, {0, 0, 0}).has_value(),
        "non-orthogonal basis rejected");
    check(!xrfg::reframework_view_to_world_from_basis(
        {std::numeric_limits<float>::quiet_NaN(), 0, 0}, {0, 1, 0}, {0, 0, 1}, {0, 0, 0}, {0, 0, 0}).has_value(),
        "NaN basis rejected");

    // World-camera consistency gate against alternating-camera / scene-cut jumps.
    const auto cam_eye1 = xrfg::reframework_view_to_world_from_basis(
        {1, 0, 0}, {0, 1, 0}, {0, 0, -1}, {10.564F, 2.0F, -5.0F}, {10.0, 2.0, -5.0});
    const auto cam_jump_1m = xrfg::reframework_view_to_world_from_basis(
        {1, 0, 0}, {0, 1, 0}, {0, 0, -1}, {11.696F, 2.0F, -5.0F}, {10.0, 2.0, -5.0});
    const auto cam_turned = xrfg::reframework_view_to_world_from_basis(
        {0.8660254F, 0.0F, 0.5F}, {0, 1, 0}, {0.5F, 0.0F, -0.8660254F}, {10.564F, 2.0F, -5.0F}, {10.0, 2.0, -5.0});
    check(v2w && cam_eye1 && cam_jump_1m && cam_turned, "camera consistency test matrices valid");
    if (v2w && cam_eye1 && cam_jump_1m && cam_turned) {
        const auto expected_eye1 = xrfg::uevr_multiply(l2r, *v2w);
        float d = 0.0F;
        double t = 0.0;
        check(xrfg::reframework_world_camera_consistent(expected_eye1, *cam_eye1, 1.0F, &d, &t) &&
              near_f(d, 0.0F, 1e-3F) && t < 0.1,
            "consistent 0 mm stereo peer accepted");
        check(!xrfg::reframework_world_camera_consistent(expected_eye1, *cam_jump_1m, 1.0F, &d, &t) &&
              d > 1.1F,
            "1.13 m alternating camera jump rejected");
        check(!xrfg::reframework_world_camera_consistent(expected_eye1, *cam_turned, 1.0F, &d, &t) &&
              t > 29.0,
            "30-degree camera rotation jump rejected");
    }
}

void test_frame_splitting_and_timing() {
    // Very Late sync (default): no frame in progress at Eye 0 release.
    check(xrfg::reframework_decide_insert_action(true, true, false) ==
          xrfg::ReFrameworkInsertAction::very_late_wait_begin_end,
        "Very Late first eye => Wait->Begin->End");
    // Early/Late sync: frame already in progress at Eye 0 release.
    check(xrfg::reframework_decide_insert_action(true, true, true) ==
          xrfg::ReFrameworkInsertAction::active_frame_end_wait_begin,
        "Early/Late first eye => End->Wait->Begin");
    // Second eye in any sync mode.
    check(xrfg::reframework_decide_insert_action(true, false, false) ==
          xrfg::ReFrameworkInsertAction::capture_second_frame_pose,
        "Very Late second eye => capture_second_frame_pose");
    check(xrfg::reframework_decide_insert_action(true, false, true) ==
          xrfg::ReFrameworkInsertAction::capture_second_frame_pose,
        "Early/Late second eye => capture_second_frame_pose");
    // Refused reconstruction does not split or rewrite.
    check(xrfg::reframework_decide_insert_action(false, true, false) ==
          xrfg::ReFrameworkInsertAction::none,
        "refused first eye => none");
    check(xrfg::reframework_decide_insert_action(false, false, true) ==
          xrfg::ReFrameworkInsertAction::none,
        "refused second eye => none");

    // Very Late display time estimation.
    const std::int64_t period = 13'888'888; // 72 Hz
    check(xrfg::reframework_estimate_very_late_display_time(1'000'000'000, 32'000'000, period) == 1'032'000'000,
        "Very Late advances by elapsed wall time");
    check(xrfg::reframework_estimate_very_late_display_time(1'000'000'000, 2'000'000, period) == 1'000'000'000 + period,
        "Very Late advances by at least one display period");
    check(xrfg::reframework_estimate_very_late_display_time(1'000'000'000, 900'000'000, period) == 1'250'000'000,
        "Very Late clamps stall elapsed time to 250 ms");

    // Monotonic displayTime progression.
    check(xrfg::reframework_next_monotonic_display_time(1'020'000'000, 1'000'000'000, period) == 1'020'000'000,
        "strictly ahead displayTime preserved");
    check(xrfg::reframework_next_monotonic_display_time(1'000'000'001, 1'000'000'000, period) == 1'000'000'000 + period,
        "near-duplicate virtual presenter displayTime bumped by 1 period");
    // VDXR runaway regression: when previous_submitted is already far ahead of
    // real time, never ratchet further into the future than candidate + 1 period.
    const std::int64_t capped = xrfg::reframework_next_monotonic_display_time(
        1'000'000'000, 1'500'000'000, period);
    check(capped == 1'000'000'000 + period,
        "displayTime bump capped at candidate + 1 period (no VDXR runaway)");
}

void test_single_handle_foveated_eye_alternation() {
    constexpr std::uint64_t kStream = 0x5245465712345678ULL;
    xrfg::foveated::erase_stream_eye(kStream);
    xrfg::foveated::report_stream_eye_exact(kStream, 0);
    xrfg::foveated::report_stream_eye_exact(kStream, 1);

    // Real Eye 0 released (internal Eye 1 OSR release skipped) -> next eval must be Eye 1.
    xrfg::foveated::note_swapchain_eye_release(0);
    xrfg::foveated::note_swapchain_eye_release(1);
    check(xrfg::foveated::lookup_stream_eye(kStream, true) == 0,
        "after real Eye 1 release, next shared-stream eval is Eye 0");
    xrfg::foveated::note_swapchain_eye_release(0);
    check(xrfg::foveated::lookup_stream_eye(kStream, true) == 1,
        "after real Eye 0 release, next shared-stream eval is Eye 1");
    xrfg::foveated::erase_stream_eye(kStream);

    // Known AFR (stock REFramework Use AFR with OSR OFF / AER mode) when RE9 has
    // multiple recent DLSS handles (e.g. handles 1, 3, 5, 7 within 2 seconds):
    // known_afr=true locks shared_exact on the active VR stream after one eye pair.
    constexpr std::uint64_t kOldHandle = 0x5245465700000001ULL;
    constexpr std::uint64_t kActiveHandle = 0x5245465700000005ULL;
    constexpr std::uint64_t kNativeStreamA = 0x5245465700000010ULL;
    constexpr std::uint64_t kNativeStreamB = 0x5245465700000011ULL;
    xrfg::foveated::erase_stream_eye(kOldHandle);
    xrfg::foveated::erase_stream_eye(kActiveHandle);
    xrfg::foveated::erase_stream_eye(kNativeStreamA);
    xrfg::foveated::erase_stream_eye(kNativeStreamB);

    // Non-AFR multi-stream stays conservative (-1).
    xrfg::foveated::note_dlss_stream_eval(kNativeStreamA);
    xrfg::foveated::note_swapchain_eye_release(0, false);
    xrfg::foveated::note_dlss_stream_eval(kNativeStreamB);
    xrfg::foveated::note_swapchain_eye_release(1, false);
    check(xrfg::foveated::lookup_stream_eye(kNativeStreamA, true) == -1,
        "known_afr=false does not guess eye when multiple streams are recent");

    // Known AFR single-handle with a stale handle still in recent_eval_ms.
    xrfg::foveated::note_dlss_stream_eval(kOldHandle);
    xrfg::foveated::note_dlss_stream_eval(kActiveHandle);
    xrfg::foveated::note_swapchain_eye_release(0, true);
    xrfg::foveated::note_dlss_stream_eval(kActiveHandle);
    xrfg::foveated::note_swapchain_eye_release(1, true);
    check(xrfg::foveated::lookup_stream_eye(kActiveHandle, true) == 0,
        "known_afr=true alternates to Eye 0 after Eye 1 release despite multiple recent handles");
    xrfg::foveated::note_dlss_stream_eval(kActiveHandle);
    xrfg::foveated::note_swapchain_eye_release(0, true);
    check(xrfg::foveated::lookup_stream_eye(kActiveHandle, true) == 1,
        "known_afr=true alternates to Eye 1 after Eye 0 release despite multiple recent handles");

    // Known AFR dual-handle: each handle locks to its own exact eye.
    constexpr std::uint64_t kDualLeft = 0x5245465700000020ULL;
    constexpr std::uint64_t kDualRight = 0x5245465700000021ULL;
    xrfg::foveated::erase_stream_eye(kDualLeft);
    xrfg::foveated::erase_stream_eye(kDualRight);
    xrfg::foveated::note_dlss_stream_eval(kDualLeft);
    xrfg::foveated::note_swapchain_eye_release(0, true);
    xrfg::foveated::note_dlss_stream_eval(kDualRight);
    xrfg::foveated::note_swapchain_eye_release(1, true);
    check(xrfg::foveated::lookup_stream_eye(kDualLeft, true) == 0,
        "known_afr=true keeps dual-handle left stream bound to Eye 0");
    check(xrfg::foveated::lookup_stream_eye(kDualRight, true) == 1,
        "known_afr=true keeps dual-handle right stream bound to Eye 1");

    xrfg::foveated::erase_stream_eye(kOldHandle);
    xrfg::foveated::erase_stream_eye(kActiveHandle);
    xrfg::foveated::erase_stream_eye(kNativeStreamA);
    xrfg::foveated::erase_stream_eye(kNativeStreamB);
    xrfg::foveated::erase_stream_eye(kDualLeft);
    xrfg::foveated::erase_stream_eye(kDualRight);

    // Recreated dual-handle pair (e.g. RE4 handles 8/10 after 4/6 retired):
    // frame 1 of the first new handle must NOT misfire 1-handle AFR before its
    // own stream reaches 8 evaluations.
    constexpr std::uint64_t kRecreatedLeft = 0x5245465700000030ULL;
    constexpr std::uint64_t kRecreatedRight = 0x5245465700000031ULL;
    xrfg::foveated::erase_stream_eye(kRecreatedLeft);
    xrfg::foveated::erase_stream_eye(kRecreatedRight);
    xrfg::foveated::note_dlss_stream_eval(kRecreatedLeft);
    check(xrfg::foveated::lookup_stream_eye(kRecreatedLeft, true) == -1,
        "newly created dual-handle left stream does not misfire 1-handle AFR on frame 1");
    xrfg::foveated::note_dlss_stream_eval(kRecreatedRight);
    check(xrfg::foveated::lookup_stream_eye(kRecreatedRight, true) == -1,
        "recreated dual-handle right stream stays unresolved for auto-slot pairing");
    xrfg::foveated::erase_stream_eye(kRecreatedLeft);
    xrfg::foveated::erase_stream_eye(kRecreatedRight);
}

}  // namespace

int main() {
    test_config_parsing();
    test_projection_and_stereo_math();
    test_frame_splitting_and_timing();
    test_single_handle_foveated_eye_alternation();
    if (g_failures == 0) {
        std::printf("reframework_afr_osr_tests: all checks passed\n");
        return 0;
    }
    std::fprintf(stderr, "reframework_afr_osr_tests: %d failure(s)\n", g_failures);
    return 1;
}
