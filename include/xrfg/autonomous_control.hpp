#pragma once
#include "xrfg/aer_framegen_evidence.hpp"
#include "xrfg/gpu_usage_status.hpp"
#include "xrfg/cpu_usage_status.hpp"
#include "xrfg/keybinds.hpp"
#include "xrfg/rife_compile_progress.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include "xrfg/interface_metrics.hpp"

namespace xrfg::autonomous {

// Each generation menu owns its preferences. Flat fields below are the active
// editing view; select_generation saves/restores that view without cross-talk.
struct GenerationPreferences {
    int motion_vectors{};
    int preset{1};
    int scale{3};
    bool backward{};
    int separate_synthesis{}; // legacy field, follows combined Lower VRAM
    int lower_vram{};
    bool prefer_fps{true};
    bool triple_frame_gen{};
    int native_scale{100};
    int frame_multiplier{2}; // OFXR engines (non-0.2.13) & Hybrid: 2X-6X; DLSS-G/AER: 2X-4X
    bool auto_multiplier{}; // Independent pacing only (non-AER, non-OSR, non-RIFE)
    bool auto_allow_1x{}; // Optional 1X warm passthrough floor when auto_multiplier is on
    int auto_max_multiplier{4}; // 2..6 (OpticalFlow/Hybrid) or 2..4 (DLSS-G) ceiling when auto_multiplier is on
    bool operator==(const GenerationPreferences&) const = default;
};
constexpr std::size_t kGenerationProfileCount = 8; // four OFXR engines, FSR, DLSS-G, Hybrid, RIFE
constexpr auto default_generation_profiles() noexcept {
    std::array<GenerationPreferences,kGenerationProfileCount> profiles{};
    profiles[4].motion_vectors=1; // FSR
    profiles[5].motion_vectors=1; // DLSS-G
    profiles[6].motion_vectors=1; // Hybrid
    profiles[7].scale=5;
    return profiles;
}

// Plain CPU values shared between the standalone UI and the in-process layer.
// No application resource pointers cross this boundary.
// The F10 panel keeps its edges within easier eye reach at this size.
inline constexpr float kDefaultMenuScale = .75F;
struct Settings {
    bool enabled{true};
    bool advanced_mode{}; // Global INI-only AdvancedMode; mirrored into each UI snapshot
    bool realvr_match_headset_aspect{}; // Per-game LR resolution fix, read at session creation
    [[nodiscard]] bool use_realvr_headset_aspect() const noexcept {
        return realvr_match_headset_aspect;
    }
    bool afw_only{}; // per-game startup choice, independent of Neural Rendering
    bool independent_pacing{}; // startup-only; sanitize forces ON outside Advanced
    bool independent_acquire_fix{true}; // retired INI compatibility; corrected acquire is always enabled
    int pacing_buffer{}; // legacy local-build setting, retained for INI compatibility; automatic route ignores it
    int pacing_priority{}; // 0 Low Latency (Default), 1 Smooth CPU (multi-threaded games only)
    bool increase_buffer{}; // Framework2->3; native SteamVR Director already uses3; Legacy unaffected
    int pacing_mode{1}; // 0 framework, 1 sole director, 2 framework + director
    int backend{0}; // 0 FidelityFX, 1 NVIDIA reference, 2 NVIDIA new, 3 NVIDIA djules
    int motion_vectors{1}; // 0 optical flow, 1 native game guides (default matches Hybrid)
    int rife_multiplier{2}; // experimental RIFE 2X/3X/4X
    int rife_resolution{18}; // Medium; inference presets10/15/18/21/25/30/36, native output unchanged
    bool rife_legacy{}; // Advanced only, retained NVIDIA Python runtime
    bool rife_anti_shimmer{}; // RIFE: anti-aliased prefilter and stability guard for grids/fences
    int rife_model{3}; // 2 4.6, 3 4.4, 4 4.3; retired Lite IDs0/1 map to2
    int frame_generation{3}; // 0 OFXR, 1 FSR 3, 2 native DLSS Frame Generation, 3 Hybrid (default), 4 RIFE
    int hybrid_backend{}; // Hybrid's own OFXR engine: 0 FidelityFX, 1 0.2.1, 2 0.3.0 (never 0.2.13)
    int preset{1}; // 0 slow, 1 medium, 2 fast
    int scale{3}; // 0 full, 1 three-quarter, 2 half, 3 quarter, 4 fifth (RIFE only)
    bool backward{};
    int separate_synthesis{}; // legacy field, follows combined Lower VRAM
    int lower_vram{}; // checkbox: 0 off (default), 1 on
    bool prefer_fps{true};
    bool triple_frame_gen{};
    int native_scale{100};
    int frame_multiplier{2}; // OFXR engines (non-0.2.13) & Hybrid: 2X-6X; DLSS-G/AER: 2X-4X
    bool auto_multiplier{}; // Independent pacing only (non-AER, non-OSR, non-RIFE)
    bool auto_allow_1x{}; // Optional 1X warm passthrough floor when auto_multiplier is on
    int auto_max_multiplier{4}; // 2..6 (OpticalFlow/Hybrid) or 2..4 (DLSS-G) ceiling when auto_multiplier is on
    bool hybrid_depth_search{true}; // Hybrid: the game's depth keeps thin near surfaces (0.2 V505/V555)
    bool hybrid_mouse_cursor_fix{}; // Hybrid: track and interpolate baked-in VR mouse cursor (MSFS 2024, etc.)
    int hybrid_mouse_cursor_sensitivity{50}; // Cursor detection sensitivity, 0..100 (50 = default)
    int hybrid_mouse_cursor_max_size{3}; // Max cursor size in % of eye width, 1..10 (3 = default)
    int hybrid_mouse_cursor_tolerance{50}; // Sprite match & direction tolerance, 0..100 (50 = default)
    bool hybrid_mouse_cursor_debug{}; // Visual debug boxes & status pip for live cursor tuning
    bool hybrid_hud_fix{}; // Hybrid: hold a HUD and cockpit instruments still (0.2 V559-V563, V573)
    int hybrid_hud_strength{50}; // Hybrid HUD fix detection strength, 0..100 (50 = default)
    int hybrid_hud_margin{1}; // Hybrid HUD fix outer exclude margin: 0 Tight, 1 Balanced, 2 Wide, 3 Max
    int afw_mode{3}; // 0 off, 1 alternate, 2 previous, 3 combined
    bool afw_debug{};
    bool afw_clear_before_warping{};
    float afw_ignore_motion_threshold{2.5F};
    int afw_depth_dilate_mode{};
    int afw_shading_rate{}; // beta6 Combined; 0 full resolution, 4=2x2, 8=4x4
    int luke_osr{2};       // 2 OSR (default), 0 AFW (legacy); retired value 1 migrates to OSR
    bool luke_osr_lower_quality{}; // lower-rate geometry, native-resolution colour
    int luke_osr_cover{};  // OSR: band cover in depth texels beyond the hole, 0..8
    int luke_osr_trim{};   // OSR: object-edge texels replaced too, 0..2
    int luke_osr_fill{2};  // OSR: band fill gain, 1..8
    bool ofr_enabled{}; // Advanced AER framegen modifier, common to all 2X methods.
    int ofr_backend{}; // 0 FidelityFX, 1 OFXR optical flow (NVIDIA).
    int ofr_scale{2}; // 0 100%, 1 75%, 2 50%, 3 25%; per-axis flow size.
    bool ofr_swap{}; // Reverse temporal phase, never the logical eye mapping.
    bool luke_advanced{};  // Luke Ross tab: show the provider and OSR parameters
    bool nr_enabled{};
    bool nr_before_sr{false};
    int nr_inject_point{2}; // 0=Before SR, 1=After SR, 2=Post-tonemap (OpenXR, default)
    float nr_intensity{1.F};
    int nr_preset{}; // 0=Default, 1=A, 2=B, 3=C
    int nr_style{};
    float nr_local_structure{1.F};
    float nr_local_tone{1.F};
    float nr_skin_structure{-1.F};
    bool nr_auto_mask{true};
    float nr_transfer_strength{1.F};
    float nr_colour_strength{1.F};
    float nr_max_ratio{2.F};
    float nr_working_scale{1.F};
    float nr_white_point_scale{1.F};
    int nr_debug_view{};
    int nr_compare{};
    float nr_compare_split{.5F};
    float nr_compare_zoom{1.F};
    bool nr_compare_swap{};
    bool r19_camera{}; // opt-in R20/R21 adaptive display-time prediction shift to reduce black bars
    bool diagnostics{};
    bool status_json{true}; // external telemetry/export request; per profile, default on
    bool benchmark_csv{true}; // automatic suite CSV; independent of the flight log
    bool benchmark_auto_pick{true}; // per-profile, apply a measured winner only on completion
    bool overlay_enabled{true};
    int overlay_position{6}; // selected type 1..6; legacy 0 migrates to disabled/bottom
    bool confine_cursor{}; // confine mouse pointer to foreground game window during play
    float menu_scale{kDefaultMenuScale}; // physical headset interface multiplier, 0.5 to 1.25
    float menu_offset_x{}; // common-FOV centre offset, normalized -1 to 1
    float menu_offset_y{};
    std::array<GenerationPreferences, kGenerationProfileCount> generation_profiles{default_generation_profiles()};
    bool profiles_initialized{}; // legacy flat profile migration
    bool luke_shared_swapchains{true}; // INI-only startup policy: share compatible final native outputs
    bool nr_second_pass{}; // optional second NR evaluation, sharing the current model settings
    bool nr_second_pass_custom{}; // independent Pass 2 preset/style/intensity/structure/tone
    int nr_pass2_preset{}; // 0=Default, 1=A, 2=B, 3=C
    int nr_pass2_style{}; // 0..2
    float nr_pass2_intensity{1.F};
    float nr_pass2_local_structure{1.F};
    float nr_pass2_local_tone{1.F};
    float nr_global_tone{1.F}; // DLSSNR.GlobalToneStrength (0..2)
    int nr_exposure_mode{}; // 0=Format default (R11G11B10 auto), 1=Manual paper white, 2=Auto (all linear HDR, lifts dark scenes)
    // Foveated DLSS Super Resolution (companion layer XR_APILAYER_OFXR_foveated.dll).
    bool foveated_enabled{}; // default off: zero runtime overhead and zero regression risk
    int foveated_mode{}; // 0 = Fixed, 1 = Dynamic (Phase 2 eye tracking)
    float foveated_center_width{0.45F}; // 0.20 .. 0.90 of eye width
    float foveated_center_height{0.45F}; // 0.20 .. 0.90 of eye height
    float foveated_offset_x{0.0F}; // -0.25 .. 0.25 (mirrored horizontally per eye)
    float foveated_offset_y{0.0F}; // -0.25 .. 0.25
    float foveated_transition{0.10F}; // 0.02 .. 0.25 feather width fraction
    float foveated_history_guard{0.06F}; // 0.00 .. 0.15 extra evaluated margin per side
    int foveated_center_preset{4}; // 0=Game, 1=E, 2=F, 3=J, 4=K, 5=L, 6=M
    int foveated_periphery_preset{2}; // 0=Off(Bilinear), 1=Game, 2=E, 3=F, 4=J, 5=K, 6=L, 7=M
    int foveated_periphery_scale{50}; // 25, 33, 50, 67, 75, or 100
    bool foveated_debug_box{}; // draw center-box outline in headset for tuning
    bool foveated_use_optical_center{true}; // anchor box to OpenXR asymmetric FOV optical center
    bool foveated_swap_eyes{}; // swap left/right eye mapping for Foveated DLSS, NR, and Synthesis
    float foveated_gaze_smoothing{0.35F}; // 0.00..0.90 Dynamic mode fixation smoothing (saccades stay instant)
    bool foveated_elliptical_mask{}; // elliptical feathered lens mask instead of sharp rectangular corners
    bool foveated_nr{false}; // crop Neural Rendering (DLSS NR) to the foveal region (works even when Foveated DLSS is off)
    bool foveated_synthesis{false}; // simplify Hybrid depth search and OSR warp filtering outside the fovea (works even when Foveated DLSS is off)
    bool synthetic_camera{true}; // generate synthetic frames in their interpolated camera pose and submit that pose to OpenXR (default on; disable only in AdvancedMode=1)
    bool operator==(const Settings&) const = default;
};

enum class GenerationState : std::uint32_t {
    waiting, ready, paused, missing_motion, missing_depth, invalid_guides,
    invalid_stereo, recovering, busy, unavailable, runtime_missing,
    initialization_failed, dispatch_failed, temporal_mismatch, output_mismatch,
    queue_mismatch, multi_frame_unsupported, native_declined,
};
constexpr bool is_guide_fallback_state(GenerationState state) noexcept {
    switch (state) {
    case GenerationState::missing_motion:
    case GenerationState::missing_depth:
    case GenerationState::invalid_guides:
    case GenerationState::invalid_stereo:
    case GenerationState::temporal_mismatch:
    case GenerationState::output_mismatch:
    case GenerationState::queue_mismatch:
        return true;
    default:
        return false;
    }
}
// User-facing wording shared by both settings surfaces and exercised by the
// control fixtures. State describes actual generation, not just applied settings.
std::string_view generation_status_text(int mode, int motion_source, GenerationState state) noexcept;

struct SwapchainBudgetStatus {
    std::uint64_t updated_ms{};
    std::uint32_t application{}, projection{}, auxiliary{}, other{}, depth{};
    std::uint32_t current{}, synthetic{}, auxiliary_outputs{}, private_snapshots{};
    std::uint32_t fps{}, meter{}, menu{}, refused{}, total{};
    bool fallback{}, details_truncated{};
    char details[1024]{}; // problem app handles/roles/dimensions; no stack walk
    std::uint32_t unassigned_native{}; // observed endpoint without an assigned owner
};
std::string_view swapchain_budget_warning(const SwapchainBudgetStatus& value) noexcept;

// Last existing DXGI read in the game process. UI never queries the adapter.
struct VideoMemoryStatus {
    std::uint64_t updated_ms{}, used_bytes{}, budget_bytes{};
    std::uint64_t game_bytes{}, rife_private_bytes{}, rife_reserved_bytes{};
    std::uint32_t rife_process_id{};
    bool rife_active{}, rife_valid{};
};
inline constexpr int kIndependentPacingMode=4;
inline constexpr int kAfwOnlyPacingMode=3; // native AFW terminal delivery, no OFXR transport
struct RuntimeStatus {
    std::uint32_t process_id{};
    int pacing_mode{-1}; // effective session transport, independent of requested mode
    bool steamvr_runtime{};
    int afw_shading_rate{-1}; // active after successful evaluation; desired can be pending
    std::uint64_t heartbeat_ms{};
    std::uint64_t applied_revision{};
    std::uint32_t sessions{};
    std::uint32_t ready{};
    std::uint32_t pending{};
    std::uint32_t errors{};
    std::uint64_t afw_ready_frames{};
    std::uint64_t afw_projection_frames{};
    std::uint64_t nr_evaluations{};
    bool nr_running{};
    bool logging_active{};
    bool vulkan_capture_suspended{};
    bool luke_detected{}, vulkan_detected{};
    bool afw_running{}; // actual recent AFW output; IPC V487 rejects older reporters
    bool nr_model_missing{}; // in the padding before provider_error: the IPC layout stays
    bool nr_post_tonemap_fallback{}; // last padding byte before provider_error: IPC layout unchanged
    std::uint32_t provider_error{};
    std::uint32_t overlay_limit_mask{}; // 1 FPS, 2 meter, 4 headset menu; last refusal until successful retry
    InterfaceTelemetry telemetry{};
    int generation_mode{}, motion_source{};
    GenerationState generation_state{GenerationState::waiting};
    std::uint64_t upscaler_evaluations{}, upscaler_motion_inputs{}, upscaler_depth_inputs{}, upscaler_last_seen_ms{};
    bool upscaler_motion{}, upscaler_depth{};
    std::uint64_t guide_publications{}, guide_matches{}, guide_uses{};
    char message[192]{};
    SwapchainBudgetStatus swapchains{};
    unsigned dlssg_preset_request{}; // frozen process-start profile, not active NGX model proof
    VideoMemoryStatus video_memory{};
    GpuUsageStatus gpu_usage{};
    CpuUsageStatus cpu_usage{};
    bool luke_shared_swapchains{}, luke_shared_swapchains_forced{}; // active session, not requested next launch
    bool vdxr_runtime{}, vdxr_legacy{true}; // active startup transport, not next-launch preference
    std::uint32_t buffer_capacity{}; // active admission capacity; zero for native Legacy/AFW-only
    std::uint32_t eye_long_side{}; // minimum per-eye longest side of the submitted stereo scene
    bool shared_queue{}; // actual capture/OFXR queue fallback, not the requested pacing
    bool afw_flat_scene{};
    bool rife_optimizing{}; // asynchronous engine compilation; existing generation can continue
    bool rife_airframe_active{};
    bool rife_tensorrt{}; // backend used by the latest RIFE inference, independent of desired state
    bool rife_vulkan{};
    unsigned rife_max_multiplier{2}; // actual active session capability, independent of requested engine
    unsigned dlssg_max_multiplier{}; // zero unknown/unavailable; queried session SDK capacity otherwise
    bool afw_only_session{}; // active startup latch, including Independent terminal reconstruction
    bool rife_execution_active{}; // a fresh, live worker receipt exists (false is not proof of Torch)
    unsigned rife_error{}; // fresh receipt: 1 timeout, 2 unavailable, 3 optimization failure
    RifeCompileProgress rife_compile{};
    int osr_mode{-1},osr_lower_quality{-1}; // last successfully submitted reconstruction
    AerFramegenEvidenceSnapshot ofr_evidence{};
    bool ofr_running{}; // confirmed retimed output, not preparation or flag alone
    unsigned independent_aer_double_state{};
    unsigned ofr_delivery{}; // 0 learning, 1 alternating, 2 paired.
    bool uevr_osr{}; // UEVR Alternating/AFR attached as OSR's eye source, as Luke Ross is
    unsigned frame_multiplier{2}; // effective session output factor (1..6) reported by the layer, not capability/request
    unsigned gpu_vendor{}; // actual rendering adapter PCI vendor from DXCore, never DXGI spoofing
    std::uint64_t pacing_expired{};
    std::int64_t pacing_allowance_ns{};
    bool aer_input_warning{}; // manual AER enabled, input unrecognized after the detection delay
    std::uint32_t uevr_blocker_mask{}; // actionable UEVR settings blocking OSR / per-eye guides / AER
    // Companion foveated DLSS layer status (appended at end to preserve IPC offsets).
    bool foveated_layer_loaded{};
    bool foveated_active{};
    bool foveated_fallback{};
    bool foveated_optical_center_valid{};
    bool foveated_eye_tracking_supported{};
    bool foveated_eye_tracking_active{};
    bool foveated_driver_override{};
    std::uint32_t foveated_eye_width{};
    std::uint32_t foveated_eye_height{};
    std::uint32_t foveated_center_width_px{};
    std::uint32_t foveated_center_height_px{};
    std::uint32_t foveated_periph_width_px{};
    std::uint32_t foveated_periph_height_px{};
    std::uint64_t foveated_evaluations{};
    bool foveated_gpu_timing_valid{};
    bool foveated_baseline_valid{};
    float foveated_baseline_ms{};
    float foveated_dlss_ms{};
    std::uint32_t foveated_passes_per_frame{1u};
    float foveated_eval_interval_ms{};
    float foveated_gaze_u{0.5F};
    float foveated_gaze_v{0.5F};
    char foveated_message[128]{};
    unsigned app_thread_model{}; // 0 unknown, 1 single-threaded, 2 multi-threaded
    bool auto_multiplier_active{}; // true while Independent auto FG multiplier is governing this session
    bool reframework_osr{}; // stock REFramework AFR attached as OSR's eye source
    std::uint32_t eye_width{}; // active OpenXR primary stereo per-eye width (pixels)
    std::uint32_t eye_height{}; // active OpenXR primary stereo per-eye height (pixels)
    int luke_render_mode{-1}; // [RVR] RenderMode2 from RealVR.ini when Luke Ross is active (-1 unknown, 6 Legacy AER)
};
inline constexpr std::uint32_t kUevrBlockerGhostingFix = 1U << 0;
inline constexpr std::uint32_t kUevrBlockerSplitScreen = 1U << 1;
inline constexpr std::uint32_t kUevrBlockerSceneView = 1U << 2;
inline constexpr std::uint32_t kUevrBlockerSyncNotVeryLate = 1U << 3;
inline constexpr std::uint32_t kUevrBlockerSyncEarly = 1U << 4;
std::string uevr_blocker_warning(std::uint32_t mask);
std::string uevr_blocker_summary(std::uint32_t mask);
inline constexpr int kLukeRenderModeUnknown = -1;
inline constexpr int kLukeRenderModeLegacyAer = 6;
inline bool luke_non_legacy_aer(const RuntimeStatus& r) noexcept {
    return r.luke_detected && r.luke_render_mode >= 0 && r.luke_render_mode != kLukeRenderModeLegacyAer;
}
std::string_view luke_render_mode_name(int mode) noexcept;
std::string luke_non_legacy_aer_warning(int mode, bool aer_framegen);
std::string luke_non_legacy_aer_summary(int mode);
inline bool pacing_comparison_runtime(const RuntimeStatus& r) noexcept {
    return !r.vdxr_legacy;
}
// A source of eyes for AFW/OSR to reconstruct: Luke Ross, UEVR's Alternating/AFR,
// or stock REFramework's Use AFR.
inline bool reconstruction_source(const RuntimeStatus& r) noexcept {
    return r.luke_detected || r.uevr_osr || r.reframework_osr;
}

enum class BenchmarkMode : std::uint32_t { stereo = 0, aer = 1 };
struct BenchmarkOptions {
    BenchmarkMode mode{BenchmarkMode::stereo};
    bool include_optical{true};
    bool include_rife{true};
    bool include_hybrid{false};
    bool include_dlssg{false};
    bool include_fsr{false};
    bool include_osr{false};        // AER mode with Luke Ross or UEVR AFR attached
    bool include_fidelityfx{false}; // Auto-used on Radeon; optional on NVIDIA
    bool include_3x{true};
    bool include_4x{true};
    bool stop_at_refresh{false};    // Prune 3X/4X once 2X (or OSR-only) reaches headset Hz
    bool operator==(const BenchmarkOptions&) const = default;
};

enum class BenchmarkPhase : unsigned { idle, applying, running, complete, stopped, error, restart_required };
struct BenchmarkStatus {
    BenchmarkPhase phase{};
    bool full{}, csv{}, luke{}, advanced{}; // frozen suite scope (luke = OSR included in AER run)
    bool auto_pick{}; // frozen at start, never applies on Stop/error
    BenchmarkMode mode{BenchmarkMode::stereo};
    bool stop_at_refresh{};
    unsigned index{}, count{}, skipped{}, game_pid{}, controller_pid{};
    std::uint64_t run_id{}, revision{}, requested_ms{}, started_ms{};
    char label[80]{}, message[192]{}, csv_path[1024]{};
};
inline bool benchmark_active(const BenchmarkStatus& b) noexcept {
    return b.phase==BenchmarkPhase::applying || b.phase==BenchmarkPhase::running;
}
inline constexpr std::size_t kMaxBenchmarkResults = 48;
struct BenchmarkSummaryEntry {
    char label[80]{};
    char status[64]{};
    double fps_mean{};
    double fps_min{};
    double fps_max{};
    double latency_ms{};
    double jitter_ms{-1.0};
    double vram_mib{-1.0};
    double gpu_usage_pct{-1.0};
    double cpu_usage_pct{-1.0};
    std::uint64_t missed_slots{};
    bool valid{};
    bool winner{};
    bool cadence_valid{};
    bool estimated{};
    Settings settings{};
};
struct BenchmarkResultsSnapshot {
    std::uint64_t run_id{};
    std::uint32_t count{};
    int winner_index{-1};
    BenchmarkSummaryEntry entries[kMaxBenchmarkResults]{};
};
struct Snapshot {
    Settings desired{};
    std::uint64_t revision{1};
    RuntimeStatus runtime{};
    bool connected{}; // runtime reported within the last five seconds
    BenchmarkStatus benchmark{};
};

// Once per trial, captured in the game process on its rendering adapter.
// Unknown/unsupported reads stay invalid, never zero-filled measurements.
struct BenchmarkMemory {
    std::uint64_t revision{}, updated_ms{}, vram_bytes{}, shared_gpu_bytes{}, ram_working_set_bytes{}, ram_private_commit_bytes{};
    bool vram_valid{}, shared_gpu_valid{}, ram_valid{};
};
std::uint64_t take_benchmark_memory_request() noexcept;
void report_benchmark_memory(BenchmarkMemory memory) noexcept;

// Persistent values are independent of the original OFXR/OptiScaler profile.
// Runtime processes and the tray keep the shared mapping open; named-mutex
// publication prevents tearing and a versioned ABI rejects incompatible peers.
Snapshot snapshot() noexcept;
// Tray-global bindings: never redirected by a selected/bound game profile.
KeybindSnapshot keybinds() noexcept;
bool publish_keybinds(Keybinds value) noexcept;
bool suspend_keybinds(bool value) noexcept; // short renewable capture lease
bool request(Settings desired) noexcept;
// Publish only fields edited since base, preserving changes from another UI.
// The shared-mapping mutex acquisition never blocks the end-frame thread.
bool request_changes(const Settings& base, const Settings& desired) noexcept;
Settings merge_changes(Settings current, const Settings& base, const Settings& desired) noexcept;
void report_runtime(RuntimeStatus status) noexcept;
void report_video_memory(VideoMemoryStatus value) noexcept;
void report_gpu_usage(GpuUsageStatus value) noexcept;
void report_cpu_usage(CpuUsageStatus value) noexcept;
std::string interface_cpu_text(const Snapshot& value,std::uint64_t now_ms);
std::string interface_vram_text(const Snapshot& value);
std::string interface_gpu_text(const Snapshot& value,std::uint64_t now_ms);
std::string interface_resolution_text(const Snapshot& value);
bool interface_generation_active(const Snapshot& value) noexcept;
bool interface_afw_only_active(const Snapshot& value,std::uint64_t now_ms) noexcept;
enum class OverlaySwapchain : unsigned { fps=1, meter=2, menu=4 };
void report_overlay_limit(OverlaySwapchain surface, bool refused) noexcept;
std::string_view overlay_limit_text(std::uint32_t mask) noexcept;
// Visibility leases are independent of settings revisions and persistence.
enum class InterfaceSurface : unsigned { desktop, headset, meter, status_export };
void set_interface_visible(InterfaceSurface surface, bool visible) noexcept;
bool interface_telemetry_requested() noexcept;
void report_interface_telemetry(InterfaceTelemetry value) noexcept;
std::string_view interface_reconstruction_text(const Snapshot& value,std::uint64_t now_ms) noexcept;
std::string interface_status_text(const Snapshot& value,bool include_reconstruction=true);
bool interface_aer_active(const Snapshot&,std::uint64_t now_ms) noexcept;
std::string interface_aer_text(const Snapshot&,std::uint64_t now_ms);
std::string_view interface_aer_source_text(const Snapshot&) noexcept;
std::string_view interface_eye_identity_text(const Snapshot&, std::uint64_t now_ms) noexcept;
std::string_view interface_state_text(const Snapshot& value) noexcept;
std::string_view interface_vectors_text(const Snapshot& value, std::uint64_t now_ms) noexcept;
// Global settings are never redirected by the active game.
std::uint32_t control_channel_abi() noexcept;
std::filesystem::path global_configuration_path();
std::filesystem::path common_folder();
std::filesystem::path game_configuration_path(const std::filesystem::path& executable);
bool realvr_resolution_enabled(const wchar_t* executable) noexcept;
bool set_realvr_resolution_enabled(const wchar_t* executable, bool enabled) noexcept;
// Active game profile in-process / while attached on desktop; base otherwise.
std::filesystem::path configuration_path();
// Called before any runtime settings or startup-only resources are read.
bool initialize_game_configuration(const std::filesystem::path& executable = {}) noexcept;
bool reset_to_defaults() noexcept;
// One user configuration, with fresh defaults and no legacy file import.
bool initialize_user_configuration() noexcept;
bool write_configuration_sections(const std::filesystem::path& path, std::string_view sections) noexcept;
bool set_configuration_key(const std::filesystem::path& path, std::string_view section,
    std::string_view key, std::string_view value) noexcept;
bool benchmark_enabled() noexcept; // controller/UI only; never called by frame sampling
BenchmarkResultsSnapshot benchmark_results() noexcept;
bool apply_benchmark_result(std::size_t index) noexcept;

// UI card order: 0 Hybrid (3), 1 OpticalFlow (0), 2 DLSS-G (2), 3 FSR 3.1 (1), 4 RIFE (4).
constexpr int generation_ui_index(int mode) noexcept { return mode==0 ? 1 : mode==2 ? 2 : mode==1 ? 3 : mode==4 ? 4 : 0; }
constexpr int generation_from_ui(int index) noexcept { return index==1 ? 0 : index==2 ? 2 : index==3 ? 1 : index==4 ? 4 : 3; }
void select_generation(Settings& value, int generation, int ofxr_engine) noexcept;
Settings sanitize(Settings value) noexcept;
// OFXR's FidelityFX, 0.2.1 and 0.3.0 engines and Hybrid: the routes whose
// frame_multiplier (2X-6X) applies. 0.2.13 and DLSS-G keep triple_frame_gen.
[[nodiscard]] bool optical_multiplier_route(const Settings& s) noexcept;
// Independent pacing routes eligible for Auto FG multiplier (excludes AER, OSR/AFW, RIFE and Serial pacing).
[[nodiscard]] bool auto_multiplier_route(const Settings& s) noexcept;
// The output multiplier the selected route asks for.
[[nodiscard]] int generation_multiplier(const Settings& s) noexcept;
// The multiplier the layer receives as rife_multiplier: RIFE's (2X-4X),
// OFXR/Hybrid's (2X-6X), or DLSS-G's 4X (its 3X stays on triple_frame_gen).
[[nodiscard]] int runtime_multiplier(const Settings& s) noexcept;
Settings parse_settings(std::string_view text);
std::string serialize_settings(const Settings& value,bool include_global_ui=false);

struct MouseMotionSample {
    bool active{};
    bool has_delta{};
    float dx{};
    float dy{};
};
void note_mouse_motion(float dx, float dy, bool raw_source = true) noexcept;
void reset_mouse_motion() noexcept;
[[nodiscard]] MouseMotionSample sample_mouse_motion(std::uint64_t now_ms) noexcept;

} // namespace xrfg::autonomous
