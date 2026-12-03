#include "xrfg/autonomous_control.hpp"
#include "xrfg/elliott_meter.hpp"
#include "xrfg/foveated_dlss.hpp"
#include "xrfg/foveated_math.hpp"
#include "xrfg/fps_overlay_model.hpp"
#include "xrfg/implicit_layer.hpp"
#include "xrfg/standalone_launcher.hpp"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>

namespace {

int failures = 0;

void expect(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++failures;
    }
}

bool near(float a, float b, float eps = 1e-3f) {
    return std::fabs(a - b) <= eps;
}

void test_optical_center() {
    using namespace xrfg::foveated;
    // Symmetric FOV -> exact (0.5, 0.5)
    const auto sym = optical_center_from_fov(-0.785398f, 0.785398f, 0.785398f, -0.785398f);
    expect(sym.valid, "symmetric FOV valid");
    expect(near(sym.u, 0.5f), "symmetric u == 0.5");
    expect(near(sym.v, 0.5f), "symmetric v == 0.5");

    // Asymmetric left eye: wider temporal (-50 deg) than nasal (+40 deg) -> u > 0.5
    const float deg = 3.14159265f / 180.0f;
    const auto left = optical_center_from_fov(-50.0f * deg, 40.0f * deg, 45.0f * deg, -50.0f * deg);
    const auto right = optical_center_from_fov(-40.0f * deg, 50.0f * deg, 45.0f * deg, -50.0f * deg);
    expect(left.valid && right.valid, "asymmetric FOV valid");
    expect(left.u > 0.55f && left.u < 0.62f, "left eye optical center shifted nasal (>0.5)");
    expect(near(left.u + right.u, 1.0f), "left and right optical centers mirror symmetrically");
    expect(left.v < 0.5f && near(left.v, right.v), "vertical optical center matches across eyes");

    // Invalid FOV rejected
    expect(!optical_center_from_fov(0.5f, 0.5f, 0.5f, -0.5f).valid, "zero horizontal span rejected");
    expect(!optical_center_from_fov(-0.5f, 0.5f, -0.5f, 0.5f).valid, "inverted vertical span rejected");

    // Symmetric Luke Ross projection matrix -> exact (0.5, 0.5) in DLSS buffer space
    std::array<float, 16> sym_proj{};
    sym_proj[0] = 0.85f; sym_proj[5] = 0.90f; sym_proj[8] = 0.0f; sym_proj[9] = 0.0f; sym_proj[11] = 1.0f;
    const auto sym_p = optical_center_from_projection(sym_proj);
    expect(sym_p.valid && near(sym_p.u, 0.5f) && near(sym_p.v, 0.5f), "symmetric projection -> (0.5, 0.5)");

    // Asymmetric off-axis projection matrix (row-vector, forward_w = -1, m[8] = -0.2 -> ndc_x = +0.2 -> u = 0.6)
    std::array<float, 16> off_proj{};
    off_proj[0] = 0.85f; off_proj[5] = 0.90f; off_proj[8] = -0.2f; off_proj[9] = 0.1f; off_proj[11] = -1.0f;
    const auto off_p = optical_center_from_projection(off_proj);
    expect(off_p.valid && near(off_p.u, 0.6f) && near(off_p.v, 0.55f), "off-axis projection optical center");
}

void test_presets() {
    using namespace xrfg::foveated;
    expect(center_preset_to_ngx(0) == 0u, "center Game == 0");
    expect(center_preset_to_ngx(1) == 5u, "center E == 5");
    expect(center_preset_to_ngx(2) == 6u, "center F == 6");
    expect(center_preset_to_ngx(3) == 10u, "center J == 10");
    expect(center_preset_to_ngx(4) == 11u, "center K == 11");
    expect(center_preset_to_ngx(5) == 12u, "center L == 12");
    expect(center_preset_to_ngx(6) == 13u, "center M == 13");

    expect(periphery_preset_to_ngx(0) == 0u, "periph Bilinear == 0");
    expect(periphery_preset_to_ngx(1) == 0u, "periph Game == 0");
    expect(periphery_preset_to_ngx(2) == 5u, "periph E == 5");
    expect(periphery_preset_to_ngx(5) == 11u, "periph K == 11");

    expect(sanitize_periphery_scale(50) == 50, "scale 50");
    expect(sanitize_periphery_scale(67) == 67, "scale 67");
    expect(sanitize_periphery_scale(75) == 75, "scale 75");
    expect(sanitize_periphery_scale(100) == 100, "scale 100");
}

void test_single_eye_and_sbs_layout() {
    using namespace xrfg::foveated;
    BoxParams bp{};
    bp.center_width = 0.45f;
    bp.center_height = 0.45f;
    bp.history_guard = 0.06f;
    bp.transition = 0.10f;
    bp.periphery_scale = 67;
    bp.use_optical_center = true;

    const EyeOpticalCenter opt_l{0.58f, 0.48f, true};
    const EyeOpticalCenter opt_r{0.42f, 0.48f, true};

    // Single-eye 2435x1907 -> 4197x3287 (Hogwarts / UEVR style odd ratio)
    const auto single = compute_eye_layout(0, 0, 2435, 1907, 0, 0, 4197, 3287, 0, 1, opt_l, bp);
    expect(single.valid, "single-eye layout valid");
    expect((single.center_render_w % 2u) == 0u && (single.center_render_h % 2u) == 0u, "center render dims even");
    expect((single.center_out_w % 2u) == 0u && (single.center_out_h % 2u) == 0u, "center out dims even");
    expect(single.disp_u0 >= single.eval_u0 && single.disp_u1 <= single.eval_u1, "disp_u inside eval_u");
    expect(single.disp_v0 >= single.eval_v0 && single.disp_v1 <= single.eval_v1, "disp_v inside eval_v");
    expect(single.periph_render_w < single.eye_render_w && single.periph_out_w < single.eye_output_w, "67% periphery smaller");
    expect(single.periph_mv_scale_x > 0.60f && single.periph_mv_scale_x < 0.72f, "periph mv scale matches 67%");

    // Double-wide SBS 4870x1907 -> 8394x3287
    const auto sbs_l = compute_eye_layout(0, 0, 4870, 1907, 0, 0, 8394, 3287, 0, 2, opt_l, bp);
    const auto sbs_r = compute_eye_layout(0, 0, 4870, 1907, 0, 0, 8394, 3287, 1, 2, opt_r, bp);
    expect(sbs_l.valid && sbs_r.valid, "SBS layouts valid");
    expect(sbs_l.eye_output_x == 0u && sbs_r.eye_output_x == 4197u, "SBS eye output origins split evenly");
    expect(sbs_l.eye_render_x == 0u && sbs_r.eye_render_x == 2435u, "SBS eye render origins split evenly");
    expect(sbs_l.center_render_x < 2435u && sbs_r.center_render_x >= 2435u, "SBS center crops stay inside their half");
}

void test_settings_roundtrip_and_manifests() {
    using namespace xrfg::autonomous;
    Settings s;
    expect(!s.foveated_enabled, "foveated_enabled defaults OFF");
    expect(s.foveated_periphery_scale == 50, "foveated_periphery_scale defaults to 50%");
    s.foveated_enabled = true;
    s.foveated_center_width = 0.52f;
    s.foveated_center_height = 0.40f;
    s.foveated_offset_x = 0.05f;
    s.foveated_offset_y = -0.04f;
    s.foveated_transition = 0.12f;
    s.foveated_history_guard = 0.08f;
    s.foveated_center_preset = 4; // K
    s.foveated_periphery_preset = 0; // Off Bilinear
    s.foveated_periphery_scale = 50;
    s.foveated_debug_box = true;
    s.foveated_use_optical_center = false;

    const std::string ini = serialize_settings(s, false);
    const Settings parsed = parse_settings(ini);
    expect(parsed.foveated_enabled == true, "INI roundtrip enabled");
    expect(near(parsed.foveated_center_width, 0.52f), "INI roundtrip width");
    expect(near(parsed.foveated_center_height, 0.40f), "INI roundtrip height");
    expect(near(parsed.foveated_offset_x, 0.05f), "INI roundtrip offset_x");
    expect(near(parsed.foveated_offset_y, -0.04f), "INI roundtrip offset_y");
    expect(near(parsed.foveated_transition, 0.12f), "INI roundtrip transition");
    expect(near(parsed.foveated_history_guard, 0.08f), "INI roundtrip guard");
    expect(parsed.foveated_center_preset == 4, "INI roundtrip center_preset");
    expect(parsed.foveated_periphery_preset == 0, "INI roundtrip periph_preset");
    expect(parsed.foveated_periphery_scale == 50, "INI roundtrip periph_scale");
    expect(parsed.foveated_debug_box == true, "INI roundtrip debug_box");
    expect(parsed.foveated_use_optical_center == false, "INI roundtrip optical_center");

    const std::filesystem::path main_manifest =
        L"C:\\Users\\test\\AppData\\Local\\ofxr-bridge\\RuntimeLayer\\v1189\\XR_APILAYER_OFXRBridge_manual-1234-5678.json";
    const auto fov_manifest = xrfg::implicit_layer::foveated_manifest_for(main_manifest);
    expect(fov_manifest.filename() == L"XR_APILAYER_OFXRBridge_foveated-1234-5678.json", "foveated_manifest_for derives matching arm id");
    const std::string json = xrfg::standalone::build_foveated_layer_manifest(
        L"C:\\ofxr\\XR_APILAYER_OFXR_foveated.dll", 1189);
    expect(json.find("\"XR_APILAYER_OFXR_foveated\"") != std::string::npos, "manifest contains layer name");
    expect(json.find("\"OFXR_DISABLE_FOVEATED_LAYER\"") != std::string::npos, "manifest contains disable env");
}

void test_gains_and_overlays() {
    using namespace xrfg::foveated;
    // Instant workload estimate: 45% K center + 67% E periphery -> meaningful positive reduction
    const float est_ke = estimate_dlss_workload_reduction_pct(0.45f, 0.45f, 0.06f, 4, 2, 67);
    const float est_bil = estimate_dlss_workload_reduction_pct(0.45f, 0.45f, 0.06f, 4, 0, 100);
    expect(est_ke > 30.0f && est_ke < 80.0f, "K center + 67% E periphery gives positive DLSS reduction");
    expect(est_bil > est_ke, "Bilinear periphery saves more DLSS work than DLSS periphery");

    // P25 percentile rejects 50% async-queue GPU preemption spikes (e.g. AER 4X separate queue).
    const float spiked[12] = {1.50f, 1.55f, 4.80f, 1.52f, 5.10f, 1.60f, 4.20f, 1.54f, 6.00f, 1.58f, 3.90f, 5.50f};
    const float p25 = percentile_value(spiked, 12u, 0.25f);
    expect(p25 >= 1.50f && p25 <= 1.60f, "P25 rejects 50% async-queue preemption spikes");

    // Trimmed mean preserves exact average across bimodal native stereo intervals ([4ms, 18ms] -> 11ms)
    // while ignoring a loading hitch.
    const float stereo_dt[10] = {4.0f, 18.0f, 4.0f, 18.0f, 4.0f, 18.0f, 4.0f, 18.0f, 4.0f, 140.0f};
    const float mean_dt = trimmed_mean_interval(stereo_dt, 10u);
    expect(near(mean_dt, 11.0f, 0.05f), "trimmed mean gives exact 11.0ms stereo eval interval despite hitch");

    // Measured GPU gain (Luke Ross 2X: 68.2 FPS -> 14.67ms DLSS interval, 3.0ms -> 1.5ms) -> -50% DLSS, +10.2% FPS
    const auto g = compute_foveated_gain(true, 3.0f, 1.5f, 1u, 14.67f, 0.0f, 0.45f, 0.45f, 0.06f, 4, 2, 67);
    expect(g.gpu_measured && g.fps_gain_valid, "measured GPU + FPS gain valid");
    expect(near(g.dlss_reduction_pct, 50.0f, 0.2f), "DLSS reduction == 50%");
    expect(near(g.saved_ms_per_frame, 1.5f, 0.01f), "saved_ms == 1.5");
    expect(near(g.est_fps_gain_pct, 10.22f, 0.2f), "est FPS gain ~10.2%");

    // Measured GPU gain (Luke Ross AER 4X: 45 FPS -> 22.22ms DLSS interval, 3.0ms -> 1.5ms) -> +6.8% FPS, NOT crushed by cycle_length_ms
    const auto g_aer4x = compute_foveated_gain(true, 3.0f, 1.5f, 1u, 22.22f, 0.0f, 0.45f, 0.45f, 0.06f, 4, 2, 67);
    expect(g_aer4x.gpu_measured && g_aer4x.fps_gain_valid, "AER 4X gain valid");
    expect(near(g_aer4x.est_fps_gain_pct, 6.75f, 0.2f), "AER 4X est FPS gain ~6.8%");

    // Measured GPU gain (Native stereo 2 passes/frame at 45 FPS: 11.11ms per-eye DLSS interval, 1.5ms saved/eye) -> +13.5% FPS, 3.0ms/frame
    const auto g_stereo = compute_foveated_gain(true, 3.0f, 1.5f, 2u, 11.11f, 0.0f, 0.45f, 0.45f, 0.06f, 4, 2, 67);
    expect(near(g_stereo.saved_ms_per_frame, 3.0f, 0.01f), "native stereo saves 3.0ms/frame");
    expect(near(g_stereo.est_fps_gain_pct, 13.50f, 0.2f), "native stereo est FPS gain ~13.5%");

    // Corner FPS overlay renders cleanly with foveated gain badge (non-empty, non-zero pixels)
    xrfg::FpsSnapshot snap{};
    snap.delivered_fps = 72.0f;
    snap.delivered_valid = true;
    snap.active = true;
    snap.foveated_active = true;
    snap.foveated_gain_is_fps = true;
    snap.foveated_gain_pct = 16;
    const auto fps_px = xrfg::rasterize_fps_overlay(192, 96, snap, false);
    expect(fps_px.size() == 192u * 96u, "corner FPS overlay rasterized with foveated badge");
    bool has_cyan_border = false;
    for (std::uint32_t p : fps_px) {
        if ((p & 0x00ffffffu) == (80u | (245u << 8) | (255u << 16))) { has_cyan_border = true; break; }
    }
    expect(has_cyan_border, "corner FPS overlay draws standout cyan foveated badge border");

    // Elliott meter renders cleanly with foveated gain banner
    xrfg::autonomous::Snapshot state{};
    state.connected = true;
    state.desired.foveated_enabled = true;
    state.runtime.heartbeat_ms = 1000;
    state.runtime.foveated_active = true;
    state.runtime.foveated_gpu_timing_valid = true;
    state.runtime.foveated_baseline_ms = 3.0f;
    state.runtime.foveated_dlss_ms = 1.5f;
    state.runtime.foveated_passes_per_frame = 1u;
    state.runtime.foveated_eval_interval_ms = 14.67f;
    state.runtime.telemetry.updated_ms = 1000;
    state.runtime.telemetry.cycle_valid = true;
    state.runtime.telemetry.cycle_length_ms = 109.5f; // AER 4X cycle length must NOT crush FPS gain
    std::uint32_t used_h = 0;
    const auto meter_px = xrfg::rasterize_elliott_meter(state, 1200, false, false, &used_h);
    expect(!meter_px.empty() && used_h > 250u, "Elliott meter rasterized with foveated gain banner");
}

} // namespace

int main() {
    test_optical_center();
    test_presets();
    test_single_eye_and_sbs_layout();
    test_settings_roundtrip_and_manifests();
    test_gains_and_overlays();
    if (failures > 0) {
        std::fprintf(stderr, "foveated_math_tests: %d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    std::printf("foveated_math_tests: all passed\n");
    return EXIT_SUCCESS;
}
