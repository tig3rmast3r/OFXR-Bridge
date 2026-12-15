#pragma once

#include <d3d12.h>
#include <nvsdk_ngx.h>
#include <cstdint>
#include <string>
#include <vector>
#include <memory>

namespace xrfg::neural_rendering {
struct Settings {
    bool enabled = false;
    bool before_sr = true;
    uint32_t inject_point = 0; // 0=Before SR, 1=After SR, 2=Post-tonemap (OpenXR)
    uint32_t preset = 0;
    float intensity = 1.f;
    uint32_t style = 0;
    float local_structure = 1.f;
    float local_tone = 1.f;
    float skin_structure = -1.f;
    bool auto_mask = true;
    float transfer_strength = 1.f;
    float colour_strength = 1.f;
    float max_ratio = 2.f;
    uint32_t debug_view = 0;
    uint32_t compare = 0;
    float compare_split = .5f;
    float compare_zoom = 1.f;
    bool compare_swap = false;
    float working_scale = 1.f;
    float white_point_scale = 1.f;
    bool diagnostic_logging = false;
    bool crash_debug = false;
    bool second_pass = false;
    bool second_pass_custom = false;
    uint32_t pass2_preset = 0;
    uint32_t pass2_style = 0;
    float pass2_intensity = 1.f;
    float pass2_local_structure = 1.f;
    float pass2_local_tone = 1.f;
    float global_tone = 1.f;
    uint32_t exposure_mode = 0; // 0=format default, 1=manual, 2=auto all HDR
    bool foveated_enabled = false;
    float foveated_width = 0.45f;
    float foveated_height = 0.45f;
    float foveated_offset_x = 0.0f;
    float foveated_offset_y = 0.0f;
    float foveated_transition = 0.10f;
    bool foveated_elliptical = true;
    bool foveated_debug_box = false;
    bool foveated_swap_eyes = false;
};
struct SubmissionReceipt {
    unsigned int handle = 0;
    uint64_t recording = 0;
    void* list = nullptr;
    std::shared_ptr<void> lifetime;
};
struct Status {
    bool enabled = false;
    bool running = false;
    bool before_sr = true;
    std::string reason;
    uint64_t evaluations = 0;
    // nvngx_dlssnr.dll, which OFXR cannot ship, was found neither beside OFXR
    // nor beside the game.
    bool model_missing = false;
    bool post_tonemap_fallback = false;
};
// Configuration is serialized with evaluation; feature creation settings retain
// the accepted debounce/rebuild behavior and one history per native SR handle.
void configure(const Settings& settings);
// Crash-debug session lifetime, independent of NR/OFXR being selected.
// Empty without Crash debug; no rendering, GPU submission or polling.
std::shared_ptr<void> observe_device_removal(IUnknown* owner) noexcept;
// Only call for an exactly identified native SR/RR handle, never DLSS-G.
// The caller's parameter table is read only; Color/Output are edited in place.
void before_sr(unsigned int native_handle_id, ID3D12GraphicsCommandList* list,
    const NVSDK_NGX_Parameter* parameters, ID3D12CommandQueue* queue = nullptr,
    int explicit_eye = -1);
void after_sr(unsigned int native_handle_id, ID3D12GraphicsCommandList* list,
    const NVSDK_NGX_Parameter* parameters, ID3D12CommandQueue* queue = nullptr,
    int explicit_eye = -1);
struct PostTonemapRequest {
    unsigned int view_id = 0;
    int physical_eye = -1; // 0=Left, 1=Right, -1=unknown
    ID3D12Device* device = nullptr;
    ID3D12CommandQueue* queue = nullptr;
    ID3D12Resource* target = nullptr;
    D3D12_RESOURCE_STATES target_state = D3D12_RESOURCE_STATE_COMMON;
    unsigned int target_x = 0, target_y = 0, target_width = 0, target_height = 0;
    ID3D12Resource* depth = nullptr;
    D3D12_RESOURCE_STATES depth_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    unsigned int depth_x = 0, depth_y = 0, depth_width = 0, depth_height = 0;
    ID3D12Resource* motion = nullptr;
    D3D12_RESOURCE_STATES motion_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    unsigned int motion_x = 0, motion_y = 0, motion_width = 0, motion_height = 0;
    float mv_scale_x = 1.0f, mv_scale_y = 1.0f;
    bool depth_inverted = false;
    bool reset = false;
    ID3D12Fence* guide_fence = nullptr;
    uint64_t guide_fence_value = 0;
    unsigned int preserve_top_rows = 0;
};
bool post_tonemap_active() noexcept;
bool post_tonemap(const PostTonemapRequest& request);
// Detach BEFORE ExecuteCommandLists, complete AFTER actual submission. The
// detached recording serial prevents reused list pointers from stealing work.
std::vector<SubmissionReceipt> take_submission_receipts(unsigned int count,
    ID3D12CommandList* const* lists);
void complete_submission(ID3D12CommandQueue* queue,
    const std::vector<SubmissionReceipt>& receipts);
// Exact detached recording was reset/freed without Execute. Recreates its
// vendor history rather than reusing GPU initialization that never executed.
void abandon_submission(const std::vector<SubmissionReceipt>& receipts);
void retire_handle(unsigned int native_handle_id);
void retry();
Status status();
// Observe an application's direct command list so NR can restore bound compute
// root signatures, root arguments, PSO, and descriptor heaps after its passes.
void set_command_list_tracking_enabled(bool enabled) noexcept;
void observe_command_list(ID3D12GraphicsCommandList* list) noexcept;
void on_command_list_reset(ID3D12GraphicsCommandList* list, ID3D12PipelineState* initial_state) noexcept;
// Execute a callback while preserving and restoring the command list's tracked
// compute/descriptor-heap bindings (reused by companion foveated compute passes).
bool run_with_preserved_command_list_state(
    ID3D12GraphicsCommandList* list,
    bool (*fn)(void*) noexcept,
    void* context) noexcept;
// Call only after application-owned NR recording/submission has quiesced.
void shutdown();
void request_capture(unsigned int frames);
} // namespace xrfg::neural_rendering
