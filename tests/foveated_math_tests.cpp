#include "xrfg/autonomous_control.hpp"
#include "xrfg/elliott_meter.hpp"
#include "xrfg/foveated_bridge.hpp"
#ifdef near
#undef near
#endif
#include "xrfg/foveated_dlss.hpp"
#include "xrfg/foveated_math.hpp"
#include "xrfg/fps_overlay_model.hpp"
#include "xrfg/implicit_layer.hpp"
#include "xrfg/optiscaler_module.hpp"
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
    expect(rr_center_preset_to_ngx(0) == 0u, "RR Game == Default");
    expect(rr_center_preset_to_ngx(1) == 4u, "RR E -> D");
    expect(rr_center_preset_to_ngx(2) == 6u, "RR F -> F");
    expect(rr_center_preset_to_ngx(4) == 5u, "RR K -> E (latest Transformer)");
    expect(rr_periphery_preset_to_ngx(0) == 0u, "RR periph Bilinear == 0");
    expect(rr_periphery_preset_to_ngx(2) == 4u, "RR periph E -> D");

    // Verify ViewToClip projection sub-frustum crop for Ray Reconstruction:
    // Full-eye 90 deg FOV (m[0]=1, m[5]=1, m[11]=-1), cropped to right half u=[0.5..1.0], top half v=[0.0..0.5].
    float full_proj[16]{};
    full_proj[0] = 1.0f;
    full_proj[5] = 1.0f;
    full_proj[11] = -1.0f;
    float crop_proj[16]{};
    crop_projection_matrix_for_subrect(full_proj, 0.5f, 0.0f, 1.0f, 0.5f, crop_proj);
    // View ray pointing to full-eye (u=0.75, v=0.25) => (x=+0.5, y=+0.5, z=-1) should project to crop NDC (0, 0).
    const float w_clip = (-1.0f) * crop_proj[11]; // +1.0
    const float x_ndc = (0.5f * crop_proj[0] + (-1.0f) * crop_proj[8]) / w_clip;
    const float y_ndc = (0.5f * crop_proj[5] + (-1.0f) * crop_proj[9]) / w_clip;
    expect(near(x_ndc, 0.0f) && near(y_ndc, 0.0f), "RR cropped ViewToClip centers sub-frustum at NDC (0,0)");

    expect(sanitize_periphery_scale(20) == 25, "scale 20 clamps to 25");
    expect(sanitize_periphery_scale(25) == 25, "scale 25");
    expect(sanitize_periphery_scale(29) == 25, "scale 29 -> 25");
    expect(sanitize_periphery_scale(30) == 33, "scale 30 -> 33");
    expect(sanitize_periphery_scale(33) == 33, "scale 33");
    expect(sanitize_periphery_scale(50) == 50, "scale 50");
    expect(sanitize_periphery_scale(67) == 67, "scale 67");
    expect(sanitize_periphery_scale(75) == 75, "scale 75");
    expect(sanitize_periphery_scale(100) == 100, "scale 100");

    expect(match_box_size_preset(0.32f, 0.32f) == 0, "Tight preset match");
    expect(match_box_size_preset(0.45f, 0.45f) == 1, "Balanced preset match");
    expect(match_box_size_preset(0.60f, 0.60f) == 2, "Wide preset match");
    expect(match_box_size_preset(0.50f, 0.40f) == -1, "Custom aspect returns -1");
    expect(near(box_size_preset_fraction(0), 0.32f), "Tight fraction 0.32");
    expect(center_preset_is_transformer(4) && center_preset_is_transformer(6), "K and M are Transformer");
    expect(!center_preset_is_transformer(1) && !center_preset_is_transformer(2), "E and F are CNN");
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

    // 25% periphery scale layout
    BoxParams bp25 = bp;
    bp25.periphery_scale = 25;
    const auto single25 = compute_eye_layout(0, 0, 2435, 1907, 0, 0, 4197, 3287, 0, 1, opt_l, bp25);
    expect(single25.valid, "single-eye 25% periphery layout valid");
    expect((single25.periph_render_w % 2u) == 0u && (single25.periph_render_h % 2u) == 0u, "25% periph render dims even");
    expect((single25.periph_out_w % 2u) == 0u && (single25.periph_out_h % 2u) == 0u, "25% periph out dims even");
    expect(single25.periph_mv_scale_x > 0.22f && single25.periph_mv_scale_x < 0.28f, "periph mv scale matches 25%");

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
    s.foveated_periphery_scale = 33;
    s.foveated_mode = 1;
    s.foveated_debug_box = true;
    s.foveated_use_optical_center = false;
    s.foveated_swap_eyes = true;
    s.foveated_gaze_smoothing = 0.42f;
    s.foveated_elliptical_mask = true;
    s.foveated_nr = true;
    s.foveated_synthesis = true;

    const std::string ini = serialize_settings(s, false);
    const Settings parsed = parse_settings(ini);
    expect(parsed.foveated_enabled == true, "INI roundtrip enabled");
    expect(parsed.foveated_mode == 1, "INI roundtrip Dynamic mode");
    expect(near(parsed.foveated_center_width, 0.52f), "INI roundtrip width");
    expect(near(parsed.foveated_center_height, 0.40f), "INI roundtrip height");
    expect(near(parsed.foveated_offset_x, 0.05f), "INI roundtrip offset_x");
    expect(near(parsed.foveated_offset_y, -0.04f), "INI roundtrip offset_y");
    expect(near(parsed.foveated_transition, 0.12f), "INI roundtrip transition");
    expect(near(parsed.foveated_history_guard, 0.08f), "INI roundtrip guard");
    expect(parsed.foveated_center_preset == 4, "INI roundtrip center_preset");
    expect(parsed.foveated_periphery_preset == 0, "INI roundtrip periph_preset");
    expect(parsed.foveated_periphery_scale == 33, "INI roundtrip periph_scale 33");
    s.foveated_periphery_scale = 25;
    expect(parse_settings(serialize_settings(s, false)).foveated_periphery_scale == 25, "INI roundtrip periph_scale 25");
    expect(parsed.foveated_debug_box == true, "INI roundtrip debug_box");
    expect(parsed.foveated_use_optical_center == false, "INI roundtrip optical_center");
    expect(parsed.foveated_swap_eyes == true, "INI roundtrip swap_eyes");
    expect(near(parsed.foveated_gaze_smoothing, 0.42f), "INI roundtrip gaze_smoothing");
    expect(parsed.foveated_elliptical_mask == true, "INI roundtrip elliptical_mask");
    expect(parsed.foveated_nr == true, "INI roundtrip foveated_nr");
    expect(parsed.foveated_synthesis == true, "INI roundtrip foveated_synthesis");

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
    expect(!g_stereo.transformer_upgrade_over_cnn, "positive gain is not flagged as cnn-upgrade cost");

    // Skyrim VR CNN->Transformer upgrade case: fast 0.40ms CNN baseline vs 0.48ms Transformer K center + 50% E periphery
    const auto g_cnn_up = compute_foveated_gain(true, 0.40f, 0.48f, 2u, 11.11f, 0.0f, 0.45f, 0.45f, 0.06f, 4, 2, 50);
    expect(g_cnn_up.gpu_measured && g_cnn_up.transformer_upgrade_over_cnn, "CNN->Transformer center upgrade detected");
    // Same timing with CNN center (E) is a real regression, NOT a Transformer upgrade
    const auto g_cnn_reg = compute_foveated_gain(true, 0.40f, 0.48f, 2u, 11.11f, 0.0f, 0.45f, 0.45f, 0.06f, 1, 2, 50);
    expect(!g_cnn_reg.transformer_upgrade_over_cnn, "CNN center slower than baseline is not flagged as Transformer upgrade");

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

void test_dynamic_eye_tracking_math() {
    using namespace xrfg::foveated;

    // 1. Gaze quaternion -> VIEW-space unit ray (+X right, +Y up, -Z forward).
    const GazeRay fwd = gaze_direction_from_quaternion(0.0f, 0.0f, 0.0f, 1.0f, true);
    expect(fwd.valid && fwd.tracked && near(fwd.x, 0.0f) && near(fwd.y, 0.0f) && near(fwd.z, -1.0f),
        "identity gaze points straight ahead (0, 0, -1)");

    // Yaw -20 deg around +Y looks RIGHT (+X).
    const float half_yaw = -20.0f * 3.14159265f / 360.0f;
    const GazeRay right20 = gaze_direction_from_quaternion(0.0f, std::sin(half_yaw), 0.0f, std::cos(half_yaw), true);
    expect(right20.valid && right20.x > 0.33f && right20.x < 0.35f && near(right20.y, 0.0f, 1e-3f) && right20.z < -0.93f,
        "negative Y yaw looks right (+X)");

    // Pitch +15 deg around +X looks UP (+Y).
    const float half_pitch = 15.0f * 3.14159265f / 360.0f;
    const GazeRay up15 = gaze_direction_from_quaternion(std::sin(half_pitch), 0.0f, 0.0f, std::cos(half_pitch), true);
    expect(up15.valid && near(up15.x, 0.0f, 1e-3f) && up15.y > 0.25f && up15.y < 0.27f && up15.z < -0.96f,
        "positive X pitch looks up (+Y)");

    // 2. Projection into Luke Ross / Streamline DLSS projection matrix (symmetric 90 deg FOV: focal=1, center=0.5).
    std::array<float, 16> proj{};
    proj[0] = 1.0f;
    proj[5] = 1.0f;
    proj[11] = -1.0f;
    const EyeProjectionInfo pinfo = projection_info_from_matrix(proj);
    expect(pinfo.optical_valid && pinfo.focal_valid && near(pinfo.optical_u, 0.5f) && near(pinfo.focal_x, 1.0f),
        "projection_info_from_matrix extracts focal + optical center");
    const EyeFovAngles empty_fov{};
    const std::array<float, 4> id_q{0.0f, 0.0f, 0.0f, 1.0f};
    const EyeOpticalCenter uv_fwd = project_gaze_to_eye_uv(fwd, empty_fov, id_q, false, true, pinfo);
    const EyeOpticalCenter uv_right = project_gaze_to_eye_uv(right20, empty_fov, id_q, false, true, pinfo);
    const EyeOpticalCenter uv_up = project_gaze_to_eye_uv(up15, empty_fov, id_q, false, true, pinfo);
    expect(near(uv_fwd.u, 0.5f) && near(uv_fwd.v, 0.5f), "straight gaze maps to (0.5, 0.5)");
    expect(uv_right.u > 0.65f && uv_right.u < 0.72f && near(uv_right.v, 0.5f, 1e-3f), "right gaze shifts u > 0.5");
    expect(near(uv_up.u, 0.5f, 1e-3f) && uv_up.v > 0.34f && uv_up.v < 0.40f, "up gaze shifts v < 0.5");

    // 3. Projection into canted native OpenXR eye (eye yawed +10 deg left; looking straight ahead shifts right in eye UV).
    const EyeFovAngles sym_fov{-0.785398f, 0.785398f, 0.785398f, -0.785398f, true};
    const float half_cant = 10.0f * 3.14159265f / 360.0f;
    const std::array<float, 4> cant_left_q{0.0f, std::sin(half_cant), 0.0f, std::cos(half_cant)};
    const EyeProjectionInfo no_proj{};
    const EyeOpticalCenter uv_canted = project_gaze_to_eye_uv(fwd, sym_fov, cant_left_q, true, false, no_proj);
    expect(uv_canted.valid && uv_canted.u > 0.58f && uv_canted.u < 0.60f,
        "canted left eye rotates VIEW gaze into eye-local space");

    // 4. Dual-speed saccade filter: fixation deadzone, instant saccade snap, 600ms blink hold, post-blink decay.
    GazeFilterState gf{};
    auto f0 = filter_gaze_uv(gf, 0.50f, 0.50f, true, 0.50f, 0.50f, 0.50f, 1000);
    expect(near(f0.u, 0.50f), "filter initializes to first tracked gaze");
    // Tiny 0.001 jitter inside deadzone -> ignored
    auto f1 = filter_gaze_uv(gf, 0.501f, 0.501f, true, 0.50f, 0.50f, 0.50f, 1016);
    expect(near(f1.u, 0.50f, 1e-4f), "fixation deadzone suppresses micro-jitter");
    // Fast saccade (+0.25 UV jump) -> snaps > 90% in a single frame
    auto f2 = filter_gaze_uv(gf, 0.75f, 0.50f, true, 0.50f, 0.50f, 0.50f, 1032);
    expect(f2.u > 0.72f, "saccade snaps near-instantly without lag");
    // Blink (200 ms untracked) -> holds last gaze position
    auto f3 = filter_gaze_uv(gf, 0.50f, 0.50f, false, 0.50f, 0.50f, 0.50f, 1232);
    expect(near(f3.u, f2.u, 1e-4f), "blink hold preserves gaze for <= 600 ms");
    // Extended tracking loss (900 ms) -> smoothly decays toward fallback center
    auto f4 = filter_gaze_uv(gf, 0.50f, 0.50f, false, 0.50f, 0.50f, 0.50f, 1932);
    expect(f4.u < f2.u && f4.u > 0.50f, "extended loss smoothly decays toward fixed optical center");

    // 5. Crop-shift MV delta compensation (both positive & negative MV_Scale).
    const auto d_pos = compute_crop_shift_mv_delta(16, -8, 1.0f, 1.0f);
    expect(near(d_pos[0], 16.0f) && near(d_pos[1], -8.0f), "MV delta with +1 scale");
    const auto d_neg = compute_crop_shift_mv_delta(16, -8, -1.0f, -1.0f);
    expect(near(d_neg[0], -16.0f) && near(d_neg[1], 8.0f), "MV delta with -1 scale (inverted UE/CP77 convention)");
    const auto d_uv = compute_crop_shift_mv_delta(20, 10, -2000.0f, 1000.0f);
    expect(near(d_uv[0], -0.01f, 1e-4f) && near(d_uv[1], 0.01f, 1e-4f), "MV delta with UV-scaled MV_Scale");

    // 6. Stream -> physical eye registry (prevents Left/Right optical-center swap on UEVR / native VR).
    constexpr std::uint64_t kStreamR = 0x2806739F0ull;
    constexpr std::uint64_t kStreamL = 0x285034410ull;
    constexpr std::uint64_t kStreamShared = 0x290000100ull;
    expect(lookup_stream_eye(kStreamR) == -1, "unknown stream returns -1");
    report_stream_eye_exact(kStreamL, 0);
    report_stream_eye_exact(kStreamR, 1);
    expect(lookup_stream_eye(kStreamL) == 0 && lookup_stream_eye(kStreamR) == 1, "exact stream eye lookup");
    // Shared single-handle stereo stream seen on both eyes returns -1 without AFR opt-in,
    // and predicts exact un-inverted next eye (1 - last_released_eye) when AFR opt-in is active.
    report_stream_eye_exact(kStreamShared, 0);
    expect(lookup_stream_eye(kStreamShared) == 0, "single eye exact report binds initially");
    report_stream_eye_exact(kStreamShared, 1);
    expect(lookup_stream_eye(kStreamShared, false) == -1, "shared 1-handle stream without AFR opt-in returns -1");
    note_swapchain_eye_release(0);
    note_swapchain_eye_release(1);
    expect(lookup_stream_eye(kStreamShared, true) == 0, "after eye 1 releases, next 1-handle AFR eval is eye 0");
    note_swapchain_eye_release(0);
    expect(lookup_stream_eye(kStreamShared, true) == 1, "after eye 0 releases, next 1-handle AFR eval is eye 1");
    erase_stream_eye(kStreamL);
    erase_stream_eye(kStreamR);
    erase_stream_eye(kStreamShared);
    expect(lookup_stream_eye(kStreamL) == -1 && lookup_stream_eye(kStreamR) == -1, "erased stream returns -1");

    // 6b. Infer physical eye directly from asymmetric ViewToClip matrix (row-vector DX & column-vector RE Engine).
    {
        const EyeOpticalCenter xr_l{0.543f, 0.489f, true};
        const EyeOpticalCenter xr_r{0.456f, 0.489f, true};
        // Row-vector DX perspective: ndc_x = proj[8] / proj[11]; u = (ndc_x + 1) * 0.5 -> proj[8] = (2u - 1) * proj[11].
        float m_left[16]{};
        m_left[0] = 0.8f; m_left[5] = 0.8f; m_left[11] = 1.0f; m_left[8] = 2.0f * 0.543f - 1.0f;
        float m_right[16]{};
        m_right[0] = 0.8f; m_right[5] = 0.8f; m_right[11] = 1.0f; m_right[8] = 2.0f * 0.456f - 1.0f;
        float m_sym[16]{};
        m_sym[0] = 0.8f; m_sym[5] = 0.8f; m_sym[11] = 1.0f; m_sym[8] = 0.0f;
        // Column-vector row-major perspective (e.g. RE Engine): proj[14] = -1, proj[11] = near (0.1), proj[2] = -(2u - 1).
        float m_col_left[16]{};
        m_col_left[0] = 0.8f; m_col_left[5] = 0.8f; m_col_left[11] = 0.1f; m_col_left[14] = -1.0f;
        m_col_left[2] = -(2.0f * 0.543f - 1.0f);
        float m_col_right[16]{};
        m_col_right[0] = 0.8f; m_col_right[5] = 0.8f; m_col_right[11] = 0.1f; m_col_right[14] = -1.0f;
        m_col_right[2] = -(2.0f * 0.456f - 1.0f);
        expect(infer_eye_from_projection_matrix(m_left, xr_l, xr_r) == 0,
            "asymmetric row-vector ViewToClip identifies left eye");
        expect(infer_eye_from_projection_matrix(m_right, xr_l, xr_r) == 1,
            "asymmetric row-vector ViewToClip identifies right eye");
        expect(infer_eye_from_projection_matrix(m_col_left, xr_l, xr_r) == 0,
            "asymmetric column-vector ViewToClip identifies left eye");
        expect(infer_eye_from_projection_matrix(m_col_right, xr_l, xr_r) == 1,
            "asymmetric column-vector ViewToClip identifies right eye");
        expect(infer_eye_from_projection_matrix(m_sym, xr_l, xr_r) == -1,
            "symmetric ViewToClip stays ambiguous (-1)");
    }

    // 7. Side-by-side stereo input/output subrect right-eye detection (e.g. Ready or Not depth atlas).
    expect(!subrects_indicate_right_eye(0, 4340, 0, 2952, 0, 0, 2952),
        "all-zero subrects are not flagged as right eye (DRS-safe)");
    expect(subrects_indicate_right_eye(0, 4340, 0, 2952, 2952, 0, 2952),
        "non-zero depth subrect base X identifies right eye");
    expect(subrects_indicate_right_eye(0, 4340, 2952, 2952, 0, 0, 2952),
        "non-zero color subrect base X identifies right eye");
    expect(subrects_indicate_right_eye(4340, 4340, 0, 2952, 0, 0, 2952),
        "non-zero output subrect base X identifies right eye");
    expect(!subrects_indicate_right_eye(0, 4340, 16, 2952, 0, 0, 2952),
        "small viewport padding offset (< render_w/2) does not falsely trigger right eye");

    // 8. Canted-display Fixed-mode optical center fusion (Pimax / Sboys3 large rotation).
    {
        const EyeFovAngles sym{-0.80f, 0.80f, 0.70f, -0.70f, true};
        const std::array<float, 4> ident{0.0f, 0.0f, 0.0f, 1.0f};
        const auto flat = optical_center_from_fov_and_orientation(sym, ident, true);
        expect(flat.valid && near(flat.u, 0.5f, 1e-4f) && near(flat.v, 0.5f, 1e-4f),
            "uncanted identity orientation preserves (0.5, 0.5) optical center");

        // Left eye canted outward +15 deg yaw around +Y; right eye canted -15 deg yaw.
        const float half_rad = 15.0f * 0.5f * 3.14159265f / 180.0f;
        const std::array<float, 4> q_left{0.0f, std::sin(half_rad), 0.0f, std::cos(half_rad)};
        const std::array<float, 4> q_right{0.0f, -std::sin(half_rad), 0.0f, std::cos(half_rad)};
        const auto oc_l = optical_center_from_fov_and_orientation(sym, q_left, true);
        const auto oc_r = optical_center_from_fov_and_orientation(sym, q_right, true);
        expect(oc_l.valid && oc_r.valid && oc_l.u > 0.60f && oc_r.u < 0.40f && near(oc_l.u + oc_r.u, 1.0f, 1e-4f),
            "canted +/-15 deg displays shift both Fixed optical centers inward to fuse straight ahead");
        expect(near(oc_l.v, 0.5f, 1e-4f) && near(oc_r.v, 0.5f, 1e-4f),
            "pure yaw cant preserves vertical optical center");
    }
}

void test_subimage_crop_mapping() {
    using namespace xrfg::foveated;

    // 1. Uncropped SBS (Ready or Not 8248x3304: full 4124x3304 per half) -> identity.
    const auto ron_l = make_eye_sub_image_rect(0, 0, 4124, 3304, 4124, 3304, 0, 0);
    const auto ron_r = make_eye_sub_image_rect(4124, 0, 4124, 3304, 4124, 3304, 4124, 0);
    expect(ron_l.valid && !ron_l.is_cropped(), "uncropped left SBS half is not cropped");
    expect(ron_r.valid && !ron_r.is_cropped(), "uncropped right SBS half is not cropped");
    expect(!buffer_uses_sub_image_crop(4124, 3304, ron_l), "uncropped half needs no buffer remap");

    // 2. Cropped UEVR swapchain (Dead Island 2: 4124x3304 eye texture, imageRect 3525x2877
    //    at x=0 for Left eye and x=598 (or 4722 in SBS) for Right eye, y=171).
    const auto di2_l = make_eye_sub_image_rect(0, 171, 3525, 2877, 4124, 3304, 0, 0);
    const auto di2_r_osr = make_eye_sub_image_rect(598, 171, 3526, 2877, 4124, 3304, 0, 0);
    const auto di2_r_sbs = make_eye_sub_image_rect(4722, 171, 3526, 2877, 4124, 3304, 4124, 0);
    expect(di2_l.valid && di2_l.is_cropped(), "DI2 left subImage is cropped");
    expect(di2_r_osr.valid && di2_r_osr.is_cropped(), "DI2 right OSR subImage is cropped");
    expect(di2_r_sbs.valid && di2_r_sbs.is_cropped(), "DI2 right SBS subImage is cropped");
    expect(near(di2_r_osr.u0, di2_r_sbs.u0, 1e-4f) && near(di2_r_osr.u1, di2_r_sbs.u1, 1e-4f),
        "DI2 OSR and SBS right subImage map to identical normalized eye bounds");
    expect(buffer_uses_sub_image_crop(4124, 3304, di2_l),
        "full 4124x3304 DLSS buffer requires subImage remap");
    expect(!buffer_uses_sub_image_crop(3525, 2877, di2_l),
        "already-cropped 3525x2877 DLSS buffer does not double-remap");

    // Asymmetric OpenXR optical centers (Left u=0.588, Right u=0.417) must land back near
    // pixel 2070 (u ~ 0.502) in the symmetric 4124px buffer so both eyes fuse dead-center.
    const EyeOpticalCenter opt_l = map_fov_uv_to_eye_buffer({0.588f, 0.50f, true}, di2_l);
    const EyeOpticalCenter opt_r = map_fov_uv_to_eye_buffer({0.417f, 0.50f, true}, di2_r_sbs);
    expect(near(opt_l.u, 0.5026f, 2e-3f), "DI2 left optical center maps to symmetric buffer center");
    expect(near(opt_r.u, 0.5015f, 2e-3f), "DI2 right optical center maps to symmetric buffer center");

    float b_l[4]{0.588f - 0.16f, 0.34f, 0.588f + 0.16f, 0.66f};
    float f_l[2]{0.032f, 0.032f};
    map_fov_bounds_to_eye_buffer(b_l, f_l, di2_l);
    float b_r[4]{0.417f - 0.16f, 0.34f, 0.417f + 0.16f, 0.66f};
    float f_r[2]{0.032f, 0.032f};
    map_fov_bounds_to_eye_buffer(b_r, f_r, di2_r_sbs);
    const float center_px_l = 0.5f * (b_l[0] + b_l[2]) * 4124.0f;
    const float center_px_r = 0.5f * (b_r[0] + b_r[2]) * 4124.0f;
    expect(std::fabs(center_px_l - center_px_r) < 10.0f,
        "mapped left/right foveated boxes align to symmetric buffer center");
    expect(near((b_l[2] - b_l[0]) * 4124.0f, 0.32f * 3525.0f, 2.0f),
        "mapped box width is 32% of displayed imageRect width");

    // 3. Portrait-eye SBS swapchain (UEVR Stellar Blade / FF7R / Lies of P: 2496x2688 per eye,
    //    4992x2688 SBS where swapchain width < 2 * height). Must still detect SBS so each eye's
    //    subImage is uncropped [0, 1] rather than fake [0, 0.5] / [0.5, 1] crops.
    expect(is_sbs_projection_subimages(true, 4992u, 0, 2496, 2496, 2496),
        "portrait-eye 4992x2688 SBS swapchain is detected as side-by-side");
    expect(is_sbs_projection_subimages(true, 4992u, 100, 2296, 2596, 2296),
        "cropped portrait-eye 4992x2688 SBS swapchain is detected as side-by-side");
    expect(!is_sbs_projection_subimages(false, 4992u, 0, 2496, 2496, 2496),
        "separate per-eye swapchains are not classified as SBS");
    expect(!is_sbs_projection_subimages(true, 2496u, 0, 2496, 0, 2496),
        "overlapping single-eye views are not classified as SBS");
    const auto sb_l = make_eye_sub_image_rect(0, 0, 2496, 2688, 2496, 2688, 0, 0);
    const auto sb_r = make_eye_sub_image_rect(2496, 0, 2496, 2688, 2496, 2688, 2496, 0);
    expect(sb_l.valid && !sb_l.is_cropped() && sb_r.valid && !sb_r.is_cropped(),
        "portrait-eye SBS halves produce uncropped [0, 1] eye subImages");
}

void test_optiscaler_typed_passthrough() {
    using namespace xrfg;
    // Outside OptiScaler: passthrough guard must not activate.
    {
        OptiscalerTypedPassthroughGuard outside(true);
        expect(!outside.active(), "passthrough guard inactive outside OptiScaler scope");
    }
    // Inside OptiScaler (slot 5) -> nested typed DLSS (slot 0) -> nested C-alias (slot 0):
    {
        OptiscalerEvaluationScope outer(true);
        outer.set_outer_stream(0x12345678ULL);
        expect(outer.outermost() && outer.active(), "outer OptiScaler scope active");
        expect(OptiscalerEvaluationScope::active_outer_stream() == 0x12345678ULL,
            "active_outer_stream exposes outer OptiScaler handle");

        OptiscalerEvaluationScope inner_dlss(false);
        expect(!inner_dlss.outermost() && inner_dlss.active(), "nested DLSS sees active OptiScaler");
        OptiscalerTypedPassthroughGuard first_typed(true);
        expect(first_typed.active(), "outermost nested typed DLSS claims passthrough");
        expect(OptiscalerEvaluationScope::active_outer_stream() == 0x12345678ULL,
            "nested typed DLSS inherits outer OptiScaler stream for eye hint lookup");

        {
            OptiscalerEvaluationScope c_alias(false);
            OptiscalerTypedPassthroughGuard duplicate_alias(true);
            expect(!duplicate_alias.active(), "nested C-alias does not double-claim passthrough");
        }
    }
    expect(OptiscalerEvaluationScope::active_outer_stream() == 0ULL,
        "outer stream clears cleanly on scope exit");
}

void test_companion_dll_unload_reload() {
    using namespace xrfg::foveated;
    expect(!resolve_api(), "resolve_api returns empty when companion DLL is not loaded");
    expect(!query_status_if_loaded().layer_loaded, "query_status_if_loaded safe when unloaded");

    wchar_t exe_path[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, exe_path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return;
    std::wstring dll_path(exe_path, len);
    const auto slash = dll_path.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return;
    dll_path.resize(slash + 1);
    dll_path += kFoveatedLayerDllName;
    if (GetFileAttributesW(dll_path.c_str()) == INVALID_FILE_ATTRIBUTES) return;

    HMODULE first = LoadLibraryW(dll_path.c_str());
    expect(first != nullptr, "loaded companion foveated DLL (first instance)");
    if (!first) return;
    {
        const auto api = resolve_api();
        expect(static_cast<bool>(api) && api->query_status != nullptr, "resolve_api succeeds on first load");
    }
    RuntimeConfig cfg{};
    cfg.enabled = false;
    cfg.region_tracking_only = true;
    cfg.center_width = 0.40f;
    cfg.center_height = 0.40f;
    cfg.offset_x = 0.10f;
    cfg.swap_eyes = false;
    configure_if_loaded(cfg);
    {
        float d0[4]{}, d1[4]{}, f0[2]{}, f1[2]{};
        bool ell{};
        expect(query_eye_region_if_loaded(0, d0, f0, &ell) && query_eye_region_if_loaded(1, d1, f1, &ell),
            "companion DLL reports regions for eye 0 and eye 1");
        const float c0 = 0.5f * (d0[0] + d0[2]);
        const float c1 = 0.5f * (d1[0] + d1[2]);
        expect(c0 > 0.55f && c1 < 0.45f, "unswapped positive offset_x shifts eye 0 right and eye 1 left");

        cfg.swap_eyes = true;
        configure_if_loaded(cfg);
        float s0[4]{}, s1[4]{};
        expect(query_eye_region_if_loaded(0, s0, f0, &ell) && query_eye_region_if_loaded(1, s1, f1, &ell),
            "companion DLL reports swapped regions for eye 0 and eye 1");
        expect(near(s0[0], d1[0], 1e-4f) && near(s0[2], d1[2], 1e-4f) &&
               near(s1[0], d0[0], 1e-4f) && near(s1[2], d0[2], 1e-4f),
            "swap_eyes exchanges left and right foveated eye regions exactly");
    }
    cfg = RuntimeConfig{};
    cfg.enabled = false;
    configure_if_loaded(cfg);
    static_cast<void>(query_status_if_loaded());

    // Simulate xrDestroyInstance unloading XR_APILAYER_OFXR_foveated.dll.
    expect(FreeLibrary(first) != FALSE, "FreeLibrary unloads first companion DLL instance");
    expect(GetModuleHandleW(kFoveatedLayerDllName) == nullptr, "companion DLL is actually unmapped after FreeLibrary");
    expect(!resolve_api(), "resolve_api does not return stale pointer after FreeLibrary");
    expect(!query_status_if_loaded().layer_loaded, "query_status_if_loaded does not fault after FreeLibrary");
    configure_if_loaded(cfg);

    // Simulate re-entering VR with a fresh xrCreateInstance load.
    HMODULE second = LoadLibraryW(dll_path.c_str());
    expect(second != nullptr, "reloaded companion foveated DLL (second instance)");
    if (second) {
        {
            const auto api = resolve_api();
            expect(static_cast<bool>(api) && api->query_status != nullptr, "resolve_api succeeds after reload");
        }
        configure_if_loaded(cfg);
        static_cast<void>(query_status_if_loaded());
        expect(FreeLibrary(second) != FALSE, "FreeLibrary unloads second companion DLL instance");
    }
    expect(!resolve_api(), "resolve_api returns empty after second unload");
}

void test_shared_afr_cross_eye_crop_shift_mv() {
    // Verify that shared single-handle AFR cross-eye canted crop hops (e.g. Pimax
    // ±10° canted Eye 0 cx=1492 <-> Eye 1 cx=676) cancel the game's cross-eye MV
    // (+813 px from optical center 2253 -> 1440) regardless of MV_Scale sign/units.
    constexpr int eye0_cx = 1492;
    constexpr int eye1_cx = 676;
    constexpr float eye0_obj_x = 2253.0f; // local x = 761
    constexpr float eye1_obj_x = 1440.0f; // local x = 764
    constexpr float game_mv_px_0_to_1 = eye0_obj_x - eye1_obj_x; // +813 px (prev - curr)
    constexpr int dx_0_to_1 = eye1_cx - eye0_cx;                 // -816 px (curr_origin - prev_origin)

    for (float mv_scale : {1.0f, -1.0f, 3819.0f, -3819.0f}) {
        const float raw_mv = game_mv_px_0_to_1 / mv_scale;
        const auto delta = xrfg::foveated::compute_crop_shift_mv_delta(dx_0_to_1, 0, mv_scale, mv_scale);
        const float local_curr = eye1_obj_x - static_cast<float>(eye1_cx);
        const float local_prev_predicted = local_curr + (raw_mv + delta[0]) * mv_scale;
        const float local_prev_expected = eye0_obj_x - static_cast<float>(eye0_cx);
        expect(near(local_prev_predicted, local_prev_expected, 1e-3f),
            "shared AFR cross-eye crop shift cancels canted MV for all MV_Scale conventions");
    }
}

} // namespace

int main() {
    test_optical_center();
    test_presets();
    test_single_eye_and_sbs_layout();
    test_settings_roundtrip_and_manifests();
    test_gains_and_overlays();
    test_dynamic_eye_tracking_math();
    test_subimage_crop_mapping();
    test_optiscaler_typed_passthrough();
    test_companion_dll_unload_reload();
    test_shared_afr_cross_eye_crop_shift_mv();
    if (failures > 0) {
        std::fprintf(stderr, "foveated_math_tests: %d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    std::printf("foveated_math_tests: all passed\n");
    return EXIT_SUCCESS;
}
