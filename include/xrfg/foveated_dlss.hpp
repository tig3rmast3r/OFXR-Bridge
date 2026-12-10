#pragma once

#include <cstdint>

struct ID3D12GraphicsCommandList;
struct ID3D11DeviceContext;
struct VkInstance_T;
struct VkPhysicalDevice_T;
struct VkDevice_T;
struct VkCommandBuffer_T;
struct NVSDK_NGX_Handle;
struct NVSDK_NGX_Parameter;

namespace xrfg::foveated {

inline constexpr std::uint32_t kApiVersion = 3u;

// Plain-data runtime configuration pushed from OFXR-Bridge to the foveated layer DLL.
struct RuntimeConfig {
    std::uint32_t size{sizeof(RuntimeConfig)};
    bool enabled{};
    int mode{};                    // 0 = Fixed, 1 = Dynamic (Phase 2)
    float center_width{0.45f};     // 0.20 .. 0.90
    float center_height{0.45f};    // 0.20 .. 0.90
    float offset_x{0.0f};          // -0.25 .. 0.25 (mirrored horizontally per eye)
    float offset_y{0.0f};          // -0.25 .. 0.25
    float transition{0.10f};       // 0.02 .. 0.25
    float history_guard{0.06f};    // 0.00 .. 0.15
    int center_preset{4};          // 0=Game, 1=E, 2=F, 3=J, 4=K, 5=L, 6=M
    int periphery_preset{2};       // 0=Off (Bilinear), 1=Game, 2=E, 3=F, 4=J, 5=K, 6=L, 7=M
    int periphery_scale{50};       // 25, 33, 50, 67, 75, 100
    bool debug_box{};
    bool use_optical_center{true};
    bool diagnostics{};
    float gaze_smoothing{0.35f};   // 0.00 .. 0.90 (Dynamic mode fixation smoothing; saccades stay instant)
    bool elliptical_mask{};        // true = elliptical feathered lens mask, false = rectangular box mask
    bool region_tracking_only{};   // keep OpenXR gaze/optical-center region queries active (e.g. Foveated NR) even when Foveated DLSS is off
    bool swap_eyes{};              // swap left/right eye optical center, gaze, and offset mapping
};

// Plain-data telemetry snapshot returned by the foveated layer DLL.
struct RuntimeTelemetry {
    std::uint32_t size{sizeof(RuntimeTelemetry)};
    bool layer_loaded{};
    bool active{};
    bool fallback{};
    bool optical_center_valid{};
    bool eye_tracking_supported{};
    bool eye_tracking_active{};    // live tracked gaze ray from XR_EXT_eye_gaze_interaction
    bool driver_override{};
    std::uint32_t eye_width{};
    std::uint32_t eye_height{};
    std::uint32_t center_width_px{};
    std::uint32_t center_height_px{};
    std::uint32_t periph_width_px{};
    std::uint32_t periph_height_px{};
    std::uint64_t evaluations{};
    bool gpu_timing_valid{};       // both baseline and foveated D3D12 GPU timestamps measured
    bool baseline_valid{};         // original full-eye DLSS GPU timestamp measured
    float dlss_baseline_ms{};      // P25 uncontended GPU ms of original full-eye DLSS pass
    float dlss_foveated_ms{};      // P25 uncontended GPU ms of foveated split-pass (pack + DLSS + composite)
    std::uint32_t passes_per_frame{1u}; // 1 for Luke AER / SBS, 2 for per-eye stereo
    float dlss_eval_interval_ms{}; // rolling average wall-clock interval between DLSS evaluations
    float gaze_u{0.5f};            // filtered gaze U in [0, 1] (for live UI preview)
    float gaze_v{0.5f};            // filtered gaze V in [0, 1] (for live UI preview)
    char message[128]{};
};

// Unhooked NVIDIA NGX function pointers provided by OFXR's NGX boundary so
// the foveated DLL creates/evaluates/releases its private center/periphery SR
// handles directly on the real NVIDIA implementation without hook-order races.
struct D3D12NgxDispatch {
    using CreateFn = int (*)(ID3D12GraphicsCommandList*, int, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
    using EvaluateFn = int (*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, void*);
    using ReleaseFn = int (*)(NVSDK_NGX_Handle*);

    CreateFn create{};
    EvaluateFn evaluate{};
    ReleaseFn release{};
};

struct D3D11NgxDispatch {
    using CreateFn = int (*)(ID3D11DeviceContext*, int, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
    using EvaluateFn = int (*)(ID3D11DeviceContext*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, void*);
    using ReleaseFn = int (*)(NVSDK_NGX_Handle*);

    CreateFn create{};
    EvaluateFn evaluate{};
    ReleaseFn release{};
};

struct VulkanNgxDispatch {
    using CreateFn = int (*)(VkCommandBuffer_T*, int, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
    using Create1Fn = int (*)(VkDevice_T*, VkCommandBuffer_T*, int, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
    using EvaluateFn = int (*)(VkCommandBuffer_T*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, void*);
    using ReleaseFn = int (*)(NVSDK_NGX_Handle*);

    VkInstance_T* instance{};
    VkPhysicalDevice_T* physical_device{};
    VkDevice_T* device{};
    void* vk_get_instance_proc_addr{}; // PFN_vkGetInstanceProcAddr
    void* vk_get_device_proc_addr{};   // PFN_vkGetDeviceProcAddr

    CreateFn create{};
    Create1Fn create1{};
    EvaluateFn evaluate{};
    ReleaseFn release{};
};

// Immutable metadata about the game's original DLSS SR feature handle.
struct SourceFeatureInfo {
    std::uint32_t handle_id{};
    int create_flags{};
    bool flags_known{};
    std::uint32_t width{};
    std::uint32_t height{};
    std::uint32_t out_width{};
    std::uint32_t out_height{};
    int perf_quality{};
    bool perf_quality_known{};
    std::uint32_t creation_node_mask{1u};
    std::uint32_t visibility_node_mask{1u};
    int eye_hint{-1}; // -1 = unknown/auto, 0 = left, 1 = right
    bool luke_detected{}; // true for Luke Ross R.E.A.L. VR (symmetric pre-crop DLSS buffer)
    bool dlss_optical_valid{}; // exact optical center projected from game's DLSS view_to_clip
    float dlss_optical_u{0.5f};
    float dlss_optical_v{0.5f};
    bool dlss_focal_valid{};   // exact horizontal/vertical focal lengths from game's DLSS view_to_clip
    float dlss_focal_x{};
    float dlss_focal_y{};
    bool is_ray_reconstruction{};   // true for NVSDK_NGX_Feature_RayReconstruction (nvngx_dlssd.dll)
    int rr_denoise_mode{1};         // NVSDK_NGX_Parameter_DLSS_Denoise_Mode (1 = DLUnified)
    std::uint32_t rr_roughness_mode{}; // NVSDK_NGX_Parameter_DLSS_Roughness_Mode (0 = unpacked, 1 = packed)
    std::uint32_t rr_use_hw_depth{1u}; // NVSDK_NGX_Parameter_Use_HW_Depth (0 = linear, 1 = HW depth)
    bool rr_params_known{};
};

// Exported C-ABI table retrieved from XR_APILAYER_OFXR_foveated.dll via
// GetProcAddress(mod, "OFXR_GetFoveatedApiV1").
struct ApiV1 {
    std::uint32_t version{kApiVersion};
    std::uint32_t size{sizeof(ApiV1)};

    void (*configure)(const RuntimeConfig* config) noexcept;
    void (*query_status)(RuntimeTelemetry* out) noexcept;

    void (*on_d3d12_create)(const SourceFeatureInfo* info) noexcept;
    void (*on_d3d12_release)(std::uint32_t handle_id) noexcept;

    // Returns true if the foveated engine handled the SR evaluation and wrote
    // the final composited image into the game's Output resource (setting
    // *out_ngx_result to the NGX result). Returns false to fall back to the
    // game's original forward() DLSS evaluation.
    bool (*evaluate_d3d12)(
        ID3D12GraphicsCommandList* list,
        const SourceFeatureInfo* info,
        const NVSDK_NGX_Parameter* caller_params,
        const D3D12NgxDispatch* ngx,
        int* out_ngx_result) noexcept;

    // Optional GPU timestamp brackets around a normal (non-foveated) DLSS SR
    // call so baseline_dlss_ms is measured automatically on the user's GPU.
    // begin returns a slot token (>= 0) to pass to end, or -1 if skipped.
    int (*begin_baseline_timing_d3d12)(
        ID3D12GraphicsCommandList* list,
        const SourceFeatureInfo* info,
        const NVSDK_NGX_Parameter* caller_params) noexcept;
    void (*end_baseline_timing_d3d12)(
        ID3D12GraphicsCommandList* list,
        int slot_token) noexcept;

    void (*on_d3d11_create)(const SourceFeatureInfo* info) noexcept;
    void (*on_d3d11_release)(std::uint32_t handle_id) noexcept;
    bool (*evaluate_d3d11)(
        ID3D11DeviceContext* context,
        const SourceFeatureInfo* info,
        const NVSDK_NGX_Parameter* caller_params,
        const D3D11NgxDispatch* ngx,
        int* out_ngx_result) noexcept;
    int (*begin_baseline_timing_d3d11)(
        ID3D11DeviceContext* context,
        const SourceFeatureInfo* info,
        const NVSDK_NGX_Parameter* caller_params) noexcept;
    void (*end_baseline_timing_d3d11)(
        ID3D11DeviceContext* context,
        int slot_token) noexcept;

    void (*on_vulkan_create)(const SourceFeatureInfo* info) noexcept;
    void (*on_vulkan_release)(std::uint32_t handle_id) noexcept;
    bool (*evaluate_vulkan)(
        VkCommandBuffer_T* cmd,
        const SourceFeatureInfo* info,
        const NVSDK_NGX_Parameter* caller_params,
        const VulkanNgxDispatch* ngx,
        int* out_ngx_result) noexcept;
    int (*begin_baseline_timing_vulkan)(
        VkCommandBuffer_T* cmd,
        const SourceFeatureInfo* info,
        const NVSDK_NGX_Parameter* caller_params,
        const VulkanNgxDispatch* ngx) noexcept;
    void (*end_baseline_timing_vulkan)(
        VkCommandBuffer_T* cmd,
        int slot_token) noexcept;

    void (*shutdown)() noexcept;

    // Query the live per-eye foveal region in normalized eye UV [0, 1]
    // (anchored to OpenXR optical center or live tracked eye gaze in Dynamic mode).
    // Returns true when foveated is enabled and a valid region was written.
    bool (*query_eye_region)(
        int eye_index,
        float out_disp_bounds[4],
        float out_feather_uv[2],
        bool* out_elliptical) noexcept;

    // Push the application's authoritative OpenXR projection subImage.imageRect
    // relative to its eye texture (handles cropped swapchains like UEVR even
    // when OFXR-Bridge sits above XR_APILAYER_OFXR_foveated or uses private_runtime).
    void (*update_projection_subimage)(
        int eye_index,
        std::int32_t rect_x, std::int32_t rect_y,
        std::int32_t rect_w, std::int32_t rect_h,
        std::uint32_t eye_tex_w, std::uint32_t eye_tex_h,
        std::uint32_t eye_origin_x, std::uint32_t eye_origin_y) noexcept;

    // Query the static straight-ahead optical center for one eye in full
    // eye-buffer UV [0, 1]^2 (OpenXR XrFovf + cant orientation mapped through
    // subImage.imageRect, independent of Dynamic gaze or foveated enable state).
    bool (*query_eye_optical_center)(
        int eye_index,
        float out_uv[2]) noexcept;
};

using PFN_OFXR_GetFoveatedApiV1 = const ApiV1* (*)() noexcept;

inline constexpr wchar_t kFoveatedLayerDllName[] = L"XR_APILAYER_OFXR_foveated.dll";
inline constexpr char kFoveatedApiExportName[] = "OFXR_GetFoveatedApiV1";

} // namespace xrfg::foveated
