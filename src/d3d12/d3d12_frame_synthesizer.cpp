#include "xrfg/d3d12_frame_synthesizer.hpp"
#include "xrfg/d3d12_rife.hpp"
#include "rife_dependency_timing.hpp"
#include "xrfg/d3d12_native_dlssg.hpp"
#include "xrfg/fsr_guide_geometry.hpp"
#include "xrfg/luke_aer_guide_geometry.hpp"
#include "xrfg/uevr_aer_guide_geometry.hpp"
#include "xrfg/d3d12_guide_composer.hpp"
#include "xrfg/d3d12_guide_ownership.hpp"
#include "xrfg/half_rate_guide_cadence.hpp"
#include "xrfg/fsr_frame_generation.hpp"
#include "xrfg/gpu_flight_diagnostics.hpp"
#include "xrfg/two_frame_capture.hpp"
#include "d3d12_fsr_frame_generator.hpp"
#include "xrfg/d3d12_ram_timing.hpp"
#include "xrfg/bridge_flight_logger.hpp"
#include "xrfg/foveated_bridge.hpp"
#include "xrfg/autonomous_control.hpp"

#include <windows.h>
#include <wrl/client.h>

#include <FidelityFX/host/backends/dx12/ffx_dx12.h>
#include <FidelityFX/host/ffx_opticalflow.h>
#include <nvOpticalFlowD3D12.h>

#include "fullscreen_vertex_shader.hpp"
#include "fsr_cinema_pixel_shader.hpp"
#include "fsr_cinema_vertex_shader.hpp"
#include "cinema_flatten_vertex_shader.hpp"
#include "cinema_flatten_pixel_shader.hpp"
#include "hybrid_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_depth_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_foveated_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_pack_flow_input_shader.hpp"
#include "hybrid_nvidia_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_nvidia_depth_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_nvidia_foveated_synthesize_midpoint_pixel_shader.hpp"
#include "depth_splat_clear_shader.hpp"
#include "depth_splat_build_shader.hpp"
#include "still_mask_build_shader.hpp"
#include "still_mask_dilate_shader.hpp"
#include "still_mask_coarse_shader.hpp"
#include "still_mask_global_shader.hpp"
#include "cursor_fix_detect_shader.hpp"
#include "cursor_fix_blobs_shader.hpp"
#include "cursor_fix_match_shader.hpp"
#include "cursor_fix_apply_vs_shader.hpp"
#include "cursor_fix_apply_ps_shader.hpp"
#include "eye_order_clear_shader.hpp"
#include "eye_order_measure_shader.hpp"
#include "hybrid_nvidia_bidirectional_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_nvidia_bidirectional_depth_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_nvidia_bidirectional_foveated_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_nvidia_fast_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_nvidia_fast_depth_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_nvidia_fast_foveated_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_nvidia_fast_bidirectional_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_nvidia_fast_bidirectional_depth_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_nvidia_fast_bidirectional_foveated_synthesize_midpoint_pixel_shader.hpp"
#include "nvidia_bidirectional_synthesize_midpoint_pixel_shader.hpp"
#include "nvidia_fast_synthesize_midpoint_pixel_shader.hpp"
#include "nvidia_fast_bidirectional_synthesize_midpoint_pixel_shader.hpp"
#include "hybrid_nvidia_pack_flow_input_shader.hpp"
#include "hybrid_nvidia_pack_luma_input_shader.hpp"
#include "nvidia_pack_flow_input_shader.hpp"
#include "nvidia_pack_luma_input_shader.hpp"
#include "nvidia_synthesize_midpoint_pixel_shader.hpp"
#include "pack_flow_input_shader.hpp"
#include "reproject_generated_pixel_shader.hpp"
#include "reproject_late_hud_pixel_shader.hpp"
#include "game_motion_synthesize_midpoint_pixel_shader.hpp"
#include "synthesize_midpoint_pixel_shader.hpp"

// Guard against [unroll] regressions that bloat DXBC and stall/OOM AMD's D3D12 shader compiler.
static_assert(sizeof(g_xrfg_cursor_fix_detect_shader) <= 32768U,
    "CursorDetectCS DXBC grew unexpectedly large; keep loops non-unrolled.");
static_assert(sizeof(g_xrfg_cursor_fix_match_shader) <= 163840U,
    "CursorMatchCS DXBC grew unexpectedly large; keep loops non-unrolled.");
static_assert(sizeof(g_xrfg_still_mask_build_shader) <= 163840U,
    "BuildStillMask DXBC grew unexpectedly large; keep loops non-unrolled.");

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cwchar>
#include <limits>
#include <mutex>
#include <new>
#include <string>
#include <utility>
#include <vector>
#include <deque>
#include <condition_variable>
#include <thread>

namespace xrfg {
namespace {

using Microsoft::WRL::ComPtr;
using GetWitcherHudlessColor = int (*)(
    std::int64_t, ID3D12Resource**) noexcept;

GetWitcherHudlessColor witcher_hudless_color_export() noexcept {
    static std::atomic<GetWitcherHudlessColor> cached{};
    if (auto* const found = cached.load(std::memory_order_acquire))
        return found;
    std::array<wchar_t, 32768> executable_path{};
    const DWORD count = GetModuleFileNameW(
        nullptr, executable_path.data(),
        static_cast<DWORD>(executable_path.size()));
    if (count == 0 || count >= executable_path.size()) return nullptr;
    wchar_t* const slash = std::wcsrchr(
        executable_path.data(), L'\\');
    if (slash == nullptr) return nullptr;
    std::wstring module_path(executable_path.data(), slash + 1);
    module_path += L"dxgi.dll";
    const HMODULE module = GetModuleHandleW(module_path.c_str());
    if (module == nullptr) return nullptr;
    auto* const function = reinterpret_cast<GetWitcherHudlessColor>(
        GetProcAddress(module, "W3VR_GetHudlessXrColorV1"));
    if (function != nullptr)
        cached.store(function, std::memory_order_release);
    return function;
}

// Optional admission record; ordinary gameplay performs no file I/O here.
void log_post_hud_admission(bool ready, std::int64_t display_time,
                            DXGI_FORMAT scene_format,
                            DXGI_FORMAT final_format) noexcept {
    if (!bridge_flight_logger().enabled()) return;
    static std::atomic<std::uint64_t> pair_count{};
    const auto pair = pair_count.fetch_add(1, std::memory_order_relaxed);
    if (pair % 120U != 0U) return;
    bridge_flight_logger().event(BridgeFlightOperation::fsr_hudless_pair,
        ready ? 120 : -120, static_cast<std::uint64_t>(display_time),
        static_cast<std::uint64_t>(scene_format), static_cast<std::uint64_t>(final_format));
}
void dred_marker(ID3D12GraphicsCommandList* command_list, const char* label) noexcept {
    if (command_list != nullptr && label != nullptr &&
        bridge_flight_logger().gpu_instrumentation_enabled()) {
        command_list->SetMarker(1U, label, static_cast<UINT>(std::strlen(label)));
    }
}

constexpr std::uint32_t kWorkSlotCount = D3D12SwapchainHistory::kSlotCount;
constexpr UINT kFidelityFxFlowBlockSize = 8;
constexpr UINT kNvidiaFlowBlockSize = 4;
constexpr UINT kEyeGapPixels = 64;
constexpr UINT kMinimumFlowDimension = 64;
constexpr UINT kMaxReprojectionViews = 2;

struct NvidiaInputScaleRatio {
    UINT numerator;
    UINT denominator;
};

[[nodiscard]] constexpr NvidiaInputScaleRatio nvidia_input_scale_ratio(
    D3D12NvidiaInputScale scale) noexcept {
    switch (scale) {
    case D3D12NvidiaInputScale::three_quarter:
        return {3U, 4U};
    case D3D12NvidiaInputScale::half:
        return {1U, 2U};
    case D3D12NvidiaInputScale::quarter:
        return {1U, 4U};
    case D3D12NvidiaInputScale::sixth: return {1U,6U};
    case D3D12NvidiaInputScale::third: return {1U,3U};
    case D3D12NvidiaInputScale::fifth:
        return {1U, 5U};
    case D3D12NvidiaInputScale::full:
    default:
        return {1U, 1U};
    }
}
// t8 the game's depth and t9 the depth splat, Hybrid's depth search; t10 the
// still mask, its HUD fix, every image slice's at half resolution; t11 where
// the depth is in its texture plus optional foveated inset geometry; t12/t13
// the optional eye-tracked foveated inset motion vectors and depth; t14 the
// precomputed 1-bit per-texel silhouette-graze mask (R8_UINT).
constexpr UINT kSrvDescriptorCount = 15;
constexpr UINT kDepthRegionFloatsPerEye = 32U;
constexpr UINT kUavDescriptorCount = 3;
constexpr UINT kDescriptorBlockSize =
    kSrvDescriptorCount + kUavDescriptorCount;
// One depth splat UAV table per eye (u0 the eye's splat slices, u1 the eye's
// graze mask slices, u2 null).
// Keep these after the eye blocks, whose pack UAVs are still used on the GPU.
constexpr UINT kSplatDescriptorBase =
    kDescriptorBlockSize * kMaxReprojectionViews;
// The still mask's likewise.
constexpr UINT kStillMaskDescriptorBase =
    kSplatDescriptorBase + kUavDescriptorCount * kMaxReprojectionViews;
// 0.2 V546: a block for the eye-order measurement, whose t10 is the other
// stream's vectors and u0 the verdict.
constexpr UINT kEyeOrderDescriptorBase = kStillMaskDescriptorBase + kUavDescriptorCount;
constexpr UINT kCursorFixSrvCount = 8U;
constexpr UINT kCursorFixUavCount = 3U;
constexpr UINT kCursorFixBlockSize = kCursorFixSrvCount + kCursorFixUavCount;
constexpr UINT kCursorFixDescriptorBase = kEyeOrderDescriptorBase + kDescriptorBlockSize;
constexpr UINT kDescriptorCount =
    kCursorFixDescriptorBase + kCursorFixBlockSize * kMaxReprojectionViews;
constexpr UINT kCursorFixGridSize = 256U;
constexpr UINT kCursorFixBlobsBytes = 16U + 128U * 16U;
constexpr UINT kCursorFixTrackStride = 64U;
constexpr UINT kCursorFixFlagSyntheticCamera = 1U;
constexpr UINT kCursorFixFlagHasGameMotion = 2U;
constexpr UINT kCursorFixFlagHasMouseDelta = 4U;
constexpr UINT kCursorFixFlagHasFoveatedInset = 8U;
constexpr UINT kCursorFixFlagFoveatedInsetOnly = 16U;
// The measurement's verdict words (frame_synthesis.hlsl, MeasureEyeOrder):
// pixels compared, pixels for the assigned stream, for the other.
constexpr UINT kEyeOrderVerdictBytes = 16;
// SynthesisFlags bit 5: an eye's splat is bound; bits 24-26: synthetic output
// count (1..5); bits 27-29: the output (0..5);
// bit 30: eye has a foveated inset at t12/t13 + t11[16..95];
// bit 31: t9 DepthSplat carries inset slices in its upper half (composition PS),
// or ClearDepthSplat/BuildDepthSplat is dispatching the inset slices (compute).
constexpr UINT kDepthSplatFlag = 32U;
constexpr UINT kDepthSplatOutputsShift = 24U;
constexpr UINT kDepthSplatOutputsMask = 7U << kDepthSplatOutputsShift;
constexpr UINT kDepthSplatOutputShift = 27U;
constexpr UINT kDepthSplatOutputMask = 7U << kDepthSplatOutputShift;
constexpr UINT kFoveatedInsetFlag = 1U << 30U;
constexpr UINT kDepthSplatInsetFlag = 1U << 31U;
constexpr UINT kDepthSplatInsetPassFlag = 1U << 31U;
// Hybrid's depth search, live for every synthesizer's next pair. On by
// default, as the setting (0.2 V532's switch was off).
std::atomic<bool> g_hybrid_depth_search{true};
// Hybrid's HUD fix (0.2 V559-V563, V573): SynthesisFlags bit 3, the
// composition holds head-locked HUD strokes, by the still mask where bit 6
// says it is bound at t10, else per pixel. Slices per image slice: the mask,
// the mask grown by a texel, and two of ages, read and written by the pair's
// parity, bit 25 of the mask passes' flags.
constexpr UINT kHudFixFlag = 8U;
constexpr UINT kStillMaskFlag = 64U;
// Six R8_UINT half-res slices per image slice: 0 raw built, 1 dilated,
// 2/3 age ping-pong, 4 raw moving-HUD delta, 5 dilated moving-HUD delta.
constexpr UINT kStillMaskSlicesPerImageSlice = 6U;
constexpr UINT kStillMaskParityShift = 25U;
// Off by default, as 0.2's switch; live for every synthesizer's next pair.
std::atomic<bool> g_hybrid_mouse_cursor_fix{false};
std::atomic<int> g_hybrid_mouse_cursor_sensitivity{50};
std::atomic<int> g_hybrid_mouse_cursor_max_size{3};
std::atomic<int> g_hybrid_mouse_cursor_tolerance{50};
std::atomic<bool> g_hybrid_mouse_cursor_debug{false};

struct StereoCursorHintSlot {
    const void* owner{};
    UINT view{};
    float y_norm{-1.0F};
    std::uint64_t updated_ms{};
};
std::mutex g_stereo_cursor_mutex;
std::array<StereoCursorHintSlot, 4> g_stereo_cursor_slots{};

void publish_stereo_cursor_y(const void* owner, UINT view, float y_norm, std::uint64_t now_ms) noexcept {
    if (!std::isfinite(y_norm) || y_norm < 0.0F || y_norm > 1.0F) return;
    std::scoped_lock lock(g_stereo_cursor_mutex);
    std::size_t target = 0;
    std::uint64_t oldest = UINT64_MAX;
    for (std::size_t i = 0; i < g_stereo_cursor_slots.size(); ++i) {
        if (g_stereo_cursor_slots[i].owner == owner && g_stereo_cursor_slots[i].view == view) {
            target = i;
            break;
        }
        if (g_stereo_cursor_slots[i].updated_ms < oldest) {
            oldest = g_stereo_cursor_slots[i].updated_ms;
            target = i;
        }
    }
    g_stereo_cursor_slots[target] = {owner, view, y_norm, now_ms};
}

void clear_stereo_cursor_owner(const void* owner) noexcept {
    std::scoped_lock lock(g_stereo_cursor_mutex);
    for (auto& s : g_stereo_cursor_slots) {
        if (s.owner == owner) s = {};
    }
}

[[nodiscard]] float query_other_eye_stereo_y(const void* owner, UINT view, std::uint64_t now_ms) noexcept {
    if (now_ms == 0ULL) return -1.0F;
    std::scoped_lock lock(g_stereo_cursor_mutex);
    float best_y = -1.0F;
    std::uint64_t best_ms = 0ULL;
    for (const auto& s : g_stereo_cursor_slots) {
        if (!s.owner || (s.owner == owner && s.view == view)) continue;
        if (s.updated_ms != 0ULL && now_ms >= s.updated_ms && (now_ms - s.updated_ms) <= 250ULL &&
            s.updated_ms >= best_ms) {
            best_ms = s.updated_ms;
            best_y = s.y_norm;
        }
    }
    return best_y;
}
std::atomic<bool> g_hybrid_hud_fix{false};
std::atomic<int> g_hybrid_hud_strength{50};
std::atomic<int> g_hybrid_hud_margin{1};
constexpr UINT kNvidiaTimestampCount = 5;
constexpr UINT kNvidiaTimestampPackBegin = 0;
constexpr UINT kNvidiaTimestampPackEnd = 1;
constexpr UINT kNvidiaTimestampEye0End = 2;
constexpr UINT kNvidiaTimestampCompositionBegin = 3;
constexpr UINT kNvidiaTimestampCompositionEnd = 4;
// Two more, written by both backends, bracketing all of a pair's GPU work.
// The NVIDIA stage marks above stay as they are; these exist so the
// FidelityFX path is measurable too, and so the span can be reported as
// absolute times rather than only as a duration.
constexpr UINT kSpanBegin = 5;
constexpr UINT kSpanEnd = 6;
constexpr UINT kTimestampCount = 7;
constexpr float kCameraTolerance = 1.0e-5F;
// Bit 4 of synthesis_flags: the synthetic is generated in a camera of its own
// rather than B's. The rotation from it into B's rides in the other view's
// mapping (apply_synthetic_camera).
constexpr UINT kSyntheticCameraFlag = 16U;
// A target camera turned from B's by less than this - two microradians, a
// few thousandths of a pixel at any eye resolution - is B's own: what a pose
// copied from B comes to after the rotation between them is formed in float.
constexpr float kPositionToleranceMeters = 1.0e-4F;
constexpr float kSyntheticCameraMinimumTurn = 1.0e-6F;
constexpr D3D12_RESOURCE_STATES kShaderReadState =
    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

[[nodiscard]] constexpr std::uint64_t pack_u32_pair(
    std::uint32_t low,
    std::uint32_t high) noexcept {
    return static_cast<std::uint64_t>(low) |
           (static_cast<std::uint64_t>(high) << 32U);
}

[[nodiscard]] std::uint64_t pack_float_pair(float low, float high) noexcept {
    return pack_u32_pair(
        std::bit_cast<std::uint32_t>(low),
        std::bit_cast<std::uint32_t>(high));
}

[[nodiscard]] constexpr std::uint64_t pack_rect_16(
    const D3D12ImageRect& rect) noexcept {
    return (static_cast<std::uint64_t>(rect.offset_x) & 0xffffULL) |
           ((static_cast<std::uint64_t>(rect.offset_y) & 0xffffULL) << 16U) |
           ((static_cast<std::uint64_t>(rect.width) & 0xffffULL) << 32U) |
           ((static_cast<std::uint64_t>(rect.height) & 0xffffULL) << 48U);
}

[[nodiscard]] constexpr D3D12ImageRect centered_aspect_rect(
    D3D12ImageRect source,
    const D3D12ImageRect& target) noexcept {
    if (source.width == 0 || source.height == 0 ||
        target.width == 0 || target.height == 0) {
        return source;
    }
    const std::uint64_t source_width = source.width;
    const std::uint64_t source_height = source.height;
    const std::uint64_t target_width = target.width;
    const std::uint64_t target_height = target.height;
    if (source_width * target_height > source_height * target_width) {
        const std::uint64_t width = std::clamp<std::uint64_t>(
            (source_height * target_width + target_height / 2U) /
                target_height,
            1U, source_width);
        source.offset_x += static_cast<std::uint32_t>(
            (source_width - width) / 2U);
        source.width = static_cast<std::uint32_t>(width);
    } else if (source_width * target_height <
               source_height * target_width) {
        const std::uint64_t height = std::clamp<std::uint64_t>(
            (source_width * target_height + target_width / 2U) /
                target_width,
            1U, source_height);
        source.offset_y += static_cast<std::uint32_t>(
            (source_height - height) / 2U);
        source.height = static_cast<std::uint32_t>(height);
    }
    return source;
}

constexpr auto kGhostSquareGuideRect = centered_aspect_rect(
    {0U, 0U, 1672U, 1672U}, {0U, 0U, 3063U, 3344U});
static_assert(kGhostSquareGuideRect.offset_x == 70U);
static_assert(kGhostSquareGuideRect.offset_y == 0U);
static_assert(kGhostSquareGuideRect.width == 1532U);
static_assert(kGhostSquareGuideRect.height == 1672U);

[[nodiscard]] bool same_identity(
    IUnknown* expected,
    IUnknown* actual) noexcept {
    if (expected == nullptr || actual == nullptr) {
        return false;
    }
    ComPtr<IUnknown> expected_identity;
    ComPtr<IUnknown> actual_identity;
    return SUCCEEDED(expected->QueryInterface(IID_PPV_ARGS(expected_identity.GetAddressOf()))) &&
           SUCCEEDED(actual->QueryInterface(IID_PPV_ARGS(actual_identity.GetAddressOf()))) &&
           expected_identity.Get() == actual_identity.Get();
}

[[nodiscard]] bool same_device(
    ID3D12Device* expected,
    ID3D12DeviceChild* object) noexcept {
    if (expected == nullptr || object == nullptr) {
        return false;
    }

    ComPtr<ID3D12Device> actual;
    return SUCCEEDED(object->GetDevice(IID_PPV_ARGS(actual.GetAddressOf()))) &&
           same_identity(expected, actual.Get());
}

[[nodiscard]] bool same_adapter(
    ID3D12Device* expected,
    ID3D12DeviceChild* object) noexcept {
    if (expected == nullptr || object == nullptr) {
        return false;
    }
    ComPtr<ID3D12Device> actual;
    if (FAILED(object->GetDevice(IID_PPV_ARGS(actual.GetAddressOf())))) {
        return false;
    }
    const LUID expected_luid = expected->GetAdapterLuid();
    const LUID actual_luid = actual->GetAdapterLuid();
    return expected_luid.HighPart == actual_luid.HighPart &&
           expected_luid.LowPart == actual_luid.LowPart;
}

[[nodiscard]] bool copy_compatible(
    const D3D12_RESOURCE_DESC& left,
    const D3D12_RESOURCE_DESC& right) noexcept {
    return left.Dimension == right.Dimension &&
           left.Width == right.Width &&
           left.Height == right.Height &&
           left.DepthOrArraySize == right.DepthOrArraySize &&
           left.MipLevels == right.MipLevels &&
           left.Format == right.Format &&
           left.SampleDesc.Count == right.SampleDesc.Count &&
           left.SampleDesc.Quality == right.SampleDesc.Quality &&
           left.Layout == right.Layout;
}

[[nodiscard]] bool compatible_view_format(
    DXGI_FORMAT resource_format,
    DXGI_FORMAT view_format) noexcept {
    switch (view_format) {
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
            return resource_format == DXGI_FORMAT_R8G8B8A8_TYPELESS ||
                   resource_format == view_format;
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
            return resource_format == DXGI_FORMAT_B8G8R8A8_TYPELESS ||
                   resource_format == view_format;
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
            return resource_format == DXGI_FORMAT_R16G16B16A16_TYPELESS ||
                   resource_format == view_format;
        case DXGI_FORMAT_R10G10B10A2_UNORM:
            return resource_format == DXGI_FORMAT_R10G10B10A2_TYPELESS ||
                   resource_format == view_format;
        default:
            return false;
    }
}

[[nodiscard]] DXGI_FORMAT linear_color_view_format(
    DXGI_FORMAT resource_format,
    DXGI_FORMAT fallback) noexcept {
    switch (resource_format) {
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    default:
        return fallback;
    }
}

[[nodiscard]] DXGI_FORMAT motion_vector_view_format(DXGI_FORMAT format) noexcept {
    switch (format) {
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
        return format;
    case DXGI_FORMAT_R16G16_TYPELESS:
        return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS:
        return DXGI_FORMAT_R32G32_FLOAT;
    default:
        return DXGI_FORMAT_UNKNOWN;
    }
}

[[nodiscard]] D3D12_RESOURCE_BARRIER transition_barrier(
    ID3D12Resource* resource,
    D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after) noexcept {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

[[nodiscard]] D3D12_RESOURCE_BARRIER uav_barrier(
    ID3D12Resource* resource) noexcept {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    barrier.UAV.pResource = resource;
    return barrier;
}

[[nodiscard]] D3D12_HEAP_PROPERTIES default_heap_properties(
    UINT node_mask) noexcept {
    D3D12_HEAP_PROPERTIES properties{};
    properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    properties.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    properties.CreationNodeMask = node_mask == 0 ? 1U : node_mask;
    properties.VisibleNodeMask = properties.CreationNodeMask;
    return properties;
}

[[nodiscard]] D3D12_RESOURCE_DESC texture2d_description(
    UINT width,
    UINT height,
    DXGI_FORMAT format,
    D3D12_RESOURCE_FLAGS flags) noexcept {
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    description.Alignment = 0;
    description.Width = width;
    description.Height = height;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.Format = format;
    description.SampleDesc.Count = 1;
    description.SampleDesc.Quality = 0;
    description.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    description.Flags = flags;
    return description;
}

[[nodiscard]] HRESULT ffx_result(FfxErrorCode result) noexcept {
    return result == FFX_OK ? S_OK : E_FAIL;
}

[[nodiscard]] HRESULT nvidia_result(NV_OF_STATUS result) noexcept {
    return result == NV_OF_SUCCESS
               ? S_OK
               : MAKE_HRESULT(
                     SEVERITY_ERROR,
                     FACILITY_ITF,
                     static_cast<unsigned>(result) & 0xffffU);
}

[[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE offset_cpu_handle(
    D3D12_CPU_DESCRIPTOR_HANDLE handle,
    UINT index,
    UINT increment) noexcept {
    handle.ptr += static_cast<SIZE_T>(index) * increment;
    return handle;
}

[[nodiscard]] D3D12_GPU_DESCRIPTOR_HANDLE offset_gpu_handle(
    D3D12_GPU_DESCRIPTOR_HANDLE handle,
    UINT index,
    UINT increment) noexcept {
    handle.ptr += static_cast<UINT64>(index) * increment;
    return handle;
}

struct CameraMapping {
    std::array<float, 4> target_to_source_rotation{};
    std::array<float, 4> source_tangents{};
    std::array<float, 4> target_tangents{};
    std::array<float, 4> source_rect{};
    std::array<float, 4> target_rect{};
};

struct SynthesisParameters {
    UINT width{};
    UINT height{};
    UINT array_size{};
    UINT packed_width{};
    UINT packed_height{};
    UINT packed_eye_stride{};
    UINT flow_width{};
    UINT flow_height{};
    UINT flow_block_size{};
    UINT view_index{};
    UINT use_game_motion{};
    UINT game_motion_padding{};
    std::array<float, 4> game_motion_rect{};
    std::array<float, 2> game_motion_scale{};
    std::array<float, 2> game_motion_jitter_delta{};
    std::array<CameraMapping, kMaxReprojectionViews> previous_mappings{};
    UINT slice{};
    // Bit 0 is the repeated-capture flag; bit 1 asks the pack shaders to
    // sRGB-encode the flow input; bits 2 and 3 describe extrapolation's
    // depth; bit 4 says the synthetic has a camera of its own
    // (kSyntheticCameraFlag); bits 8-23 carry the synthetic's position
    // between the two captures in 1/65535ths. They share a slot because the
    // root signature is full - see the assert below.
    UINT synthesis_flags{};
};

struct CursorFixConstants {
    UINT width{};
    UINT height{};
    UINT slice{};
    UINT eye_slot{};
    std::array<float, 4> target_rect{};
    std::array<float, 4> source_rect{};
    std::array<float, 4> target_tangents{};
    std::array<float, 4> source_tangents{};
    std::array<float, 4> target_to_source_rotation{};
    std::array<float, 4> synthetic_to_current_rotation{};
    std::array<float, 4> game_motion_rect{};
    std::array<float, 4> motion_output_rect{};
    std::array<float, 2> game_motion_scale{};
    std::array<float, 2> game_motion_jitter_delta{};
    std::array<float, 2> mouse_delta{};
    float fraction{0.5F};
    UINT flags{};
    float sensitivity{0.5F};
    float max_size_fraction{0.03F};
    float tolerance{0.5F};
    UINT debug_flags{};
    std::array<float, 2> prev_cursor_pos{};
    float prev_cursor_weight{};
    float stereo_hint_y{-1.0F};
};
constexpr UINT kCursorFixConstantCount =
    static_cast<UINT>(sizeof(CursorFixConstants) / sizeof(UINT));
static_assert(sizeof(CursorFixConstants) == 52U * sizeof(UINT));

struct CursorTrackCpu {
    std::uint32_t valid{};
    std::uint32_t mode{};
    std::uint32_t blob_count{};
    std::uint32_t diag_packed{};
    float posA_B[2]{};
    float posA_camB[2]{};
    float posB[2]{};
    float posB_camB[2]{};
    float half_extent[2]{};
    float confidence{};
    float pad0{};
};
static_assert(sizeof(CursorTrackCpu) == kCursorFixTrackStride);

struct FsrCinemaPanelParameters {
    std::array<float, 16> clip_positions{};
    std::array<float, 4> source_rect{};
    UINT source_width{};
    UINT source_height{};
    UINT source_slice{};
    UINT padding{};
};

constexpr UINT kFsrCinemaPanelConstantCount =
    static_cast<UINT>(sizeof(FsrCinemaPanelParameters) / sizeof(UINT));
static_assert(sizeof(FsrCinemaPanelParameters) == sizeof(UINT) * 24U);

// Packs the synthetic's position between the two captures into the spare
// bits of synthesis_flags. Zero is reserved for "not set", which the shader
// decodes as the old fixed midpoint, so a half that rounds to zero is nudged
// rather than silently meaning something else.
[[nodiscard]] constexpr UINT packed_synthesis_fraction(float fraction) noexcept {
    const float clamped = fraction < 0.0F ? 0.0F : (fraction > 1.0F ? 1.0F : fraction);
    UINT packed = static_cast<UINT>(clamped * 65535.0F + 0.5F);
    if (packed == 0U) {
        packed = 1U;
    }
    return packed << 8U;
}

constexpr UINT kSynthesisConstantCount =
    static_cast<UINT>(sizeof(SynthesisParameters) / sizeof(UINT));
static_assert(sizeof(CameraMapping) == sizeof(float) * 20U);
static_assert(sizeof(SynthesisParameters) == sizeof(UINT) * 62U);
static_assert(kSynthesisConstantCount + 2U <= 64U);

[[nodiscard]] bool finite(float value) noexcept {
    return std::isfinite(value);
}

[[nodiscard]] float quaternion_length_squared(const Quaternion& value) noexcept {
    return value.x * value.x + value.y * value.y +
           value.z * value.z + value.w * value.w;
}

[[nodiscard]] bool valid_view(const D3D12ReprojectionView& view) noexcept {
    constexpr float kHalfPi = 1.57079632679489661923F;
    const Quaternion& orientation = view.pose.orientation;
    const Vec3& position = view.pose.position;
    const D3D12FieldOfView& fov = view.fov;
    const float length_squared = quaternion_length_squared(orientation);
    return finite(orientation.x) && finite(orientation.y) &&
           finite(orientation.z) && finite(orientation.w) &&
           finite(position.x) && finite(position.y) && finite(position.z) &&
           finite(fov.angle_left) && finite(fov.angle_right) &&
           finite(fov.angle_up) && finite(fov.angle_down) &&
           length_squared > 1.0e-12F && finite(length_squared) &&
           fov.angle_left < fov.angle_right &&
           // OpenXR encodes a vertically flipped image by reversing Up/Down.
           // Preserve that signed mapping; only an empty/out-of-range FOV is invalid.
           fov.angle_down != fov.angle_up &&
           fov.angle_left > -kHalfPi && fov.angle_right < kHalfPi &&
           std::min(fov.angle_down, fov.angle_up) > -kHalfPi &&
           std::max(fov.angle_down, fov.angle_up) < kHalfPi &&
           ((view.image_rect.width == 0 && view.image_rect.height == 0) ||
            (view.image_rect.width != 0 && view.image_rect.height != 0));
}

[[nodiscard]] bool rect_within_resource(
    const D3D12ImageRect& rect,
    UINT width,
    UINT height) noexcept {
    if (rect.width == 0 && rect.height == 0) {
        return true;
    }
    return rect.width != 0 && rect.height != 0 &&
           rect.offset_x < width && rect.offset_y < height &&
           static_cast<std::uint64_t>(rect.offset_x) + rect.width <= width &&
           static_cast<std::uint64_t>(rect.offset_y) + rect.height <= height;
}

[[nodiscard]] UINT resolved_array_slice(
    const D3D12ReprojectionView& view,
    std::size_t view_index,
    std::size_t view_count,
    UINT array_size) noexcept {
    if (view.array_slice != std::numeric_limits<std::uint32_t>::max()) {
        return view.array_slice < array_size
            ? static_cast<UINT>(view.array_slice)
            : std::numeric_limits<UINT>::max();
    }
    return view_count == array_size && view_index < array_size
        ? static_cast<UINT>(view_index)
        : std::numeric_limits<UINT>::max();
}

[[nodiscard]] std::shared_ptr<const DlssMotionVectorSet> guides_in_slice_order(
    std::shared_ptr<const DlssMotionVectorSet> guides,
    std::span<const D3D12ReprojectionView> views) noexcept {
    if (!guides || !guides->array_guides_in_eye_order) return guides;
    if (views.size() != 2) return {};

    std::array<UINT, 2> eyes{};
    std::array<UINT, 2> slices{};
    for (UINT i = 0; i < eyes.size(); ++i) {
        eyes[i] = views[i].logical_eye == std::numeric_limits<UINT>::max() ? i : views[i].logical_eye;
        slices[i] = resolved_array_slice(views[i], i, views.size(), 2);
        if (eyes[i] >= 2 || slices[i] >= 2) return {};
    }
    if (eyes[0] == eyes[1] || slices[0] == slices[1]) return {};
    if (eyes[0] == slices[0]) return guides;
    try {
        auto reordered = std::make_shared<DlssMotionVectorSet>(*guides);
        std::swap(reordered->eyes[0], reordered->eyes[1]);
        reordered->array_guides_in_eye_order = false;
        return reordered;
    } catch (...) {
        return {};
    }
}

[[nodiscard]] UINT resolved_fsr_guide_eye(
    const D3D12ReprojectionView& view,
    std::size_t view_index,
    std::size_t view_count,
    UINT array_size,
    UINT guide_eye_count) noexcept {
    // Native double-wide stereo uses one physical resource slice and a DLSS
    // guide stream for each viewport. Array stereo still uses slice indices.
    if (array_size == 1 && guide_eye_count == view_count &&
        view_index < guide_eye_count) {
        return static_cast<UINT>(view_index);
    }
    const UINT slice = resolved_array_slice(
        view, view_index, view_count, array_size);
    return slice < guide_eye_count
        ? slice
        : std::numeric_limits<UINT>::max();
}

[[nodiscard]] bool rectangles_overlap(
    const D3D12ImageRect& left,
    const D3D12ImageRect& right) noexcept {
    const std::uint64_t left_right =
        static_cast<std::uint64_t>(left.offset_x) + left.width;
    const std::uint64_t left_bottom =
        static_cast<std::uint64_t>(left.offset_y) + left.height;
    const std::uint64_t right_right =
        static_cast<std::uint64_t>(right.offset_x) + right.width;
    const std::uint64_t right_bottom =
        static_cast<std::uint64_t>(right.offset_y) + right.height;
    return left.offset_x < right_right && right.offset_x < left_right &&
           left.offset_y < right_bottom && right.offset_y < left_bottom;
}

[[nodiscard]] bool valid_view_layout(
    std::span<const D3D12ReprojectionView> views,
    UINT width,
    UINT height,
    UINT array_size) noexcept {
    if (views.empty() || views.size() > kMaxReprojectionViews ||
        array_size == 0 || array_size > kMaxReprojectionViews) {
        return false;
    }
    std::array<bool, kMaxReprojectionViews> covered_slices{};
    for (std::size_t view_index = 0; view_index < views.size(); ++view_index) {
        const D3D12ReprojectionView& view = views[view_index];
        const UINT slice = resolved_array_slice(
            view,
            view_index,
            views.size(),
            array_size);
        if (slice == std::numeric_limits<UINT>::max() ||
            !valid_view(view) ||
            !rect_within_resource(view.image_rect, width, height)) {
            return false;
        }
        covered_slices[slice] = true;
        for (std::size_t preceding = 0; preceding < view_index; ++preceding) {
            if (resolved_array_slice(
                    views[preceding],
                    preceding,
                    views.size(),
                    array_size) != slice) {
                continue;
            }
            if (view.image_rect.width == 0 || view.image_rect.height == 0 ||
                views[preceding].image_rect.width == 0 ||
                views[preceding].image_rect.height == 0 ||
                rectangles_overlap(view.image_rect, views[preceding].image_rect)) {
                return false;
            }
        }
    }
    return std::all_of(
        covered_slices.begin(),
        covered_slices.begin() + array_size,
        [](bool covered) { return covered; });
}

[[nodiscard]] bool same_view_layout(
    std::span<const D3D12ReprojectionView> left,
    std::span<const D3D12ReprojectionView> right,
    UINT array_size) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    for (std::size_t view_index = 0; view_index < left.size(); ++view_index) {
        if (resolved_array_slice(
                left[view_index], view_index, left.size(), array_size) !=
                resolved_array_slice(
                    right[view_index], view_index, right.size(), array_size) ||
            left[view_index].image_rect.offset_x !=
                right[view_index].image_rect.offset_x ||
            left[view_index].image_rect.offset_y !=
                right[view_index].image_rect.offset_y ||
            left[view_index].image_rect.width !=
                right[view_index].image_rect.width ||
            left[view_index].image_rect.height !=
                right[view_index].image_rect.height) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] D3D12ImageRect resolved_rect(
    const D3D12ImageRect& rect,
    UINT width,
    UINT height) noexcept {
    return rect.width == 0 && rect.height == 0
        ? D3D12ImageRect{0, 0, width, height}
        : rect;
}

[[nodiscard]] bool views_cover_resource(
    std::span<const D3D12ReprojectionView> views,
    UINT width, UINT height, UINT array_size) noexcept {
    if (!valid_view_layout(views, width, height, array_size)) return false;
    std::array<std::uint64_t, kMaxReprojectionViews> area{};
    for (std::size_t i = 0; i < views.size(); ++i) {
        const auto r = resolved_rect(views[i].image_rect, width, height);
        area[resolved_array_slice(views[i], i, views.size(), array_size)] +=
            std::uint64_t(r.width) * r.height;
    }
    // The layout validation establishes bounded, non-overlapping rectangles.
    // Equal area therefore establishes coverage of every physical slice.
    return std::all_of(area.begin(), area.begin() + array_size,
        [&](std::uint64_t value) { return value == std::uint64_t(width) * height; });
}

void set_viewport_and_scissor(
    ID3D12GraphicsCommandList* command_list,
    const D3D12ImageRect& image_rect,
    UINT width,
    UINT height) noexcept {
    const D3D12ImageRect rect = resolved_rect(image_rect, width, height);
    const D3D12_VIEWPORT viewport{
        static_cast<float>(rect.offset_x),
        static_cast<float>(rect.offset_y),
        static_cast<float>(rect.width),
        static_cast<float>(rect.height),
        0.0F,
        1.0F,
    };
    const D3D12_RECT scissor{
        static_cast<LONG>(rect.offset_x),
        static_cast<LONG>(rect.offset_y),
        static_cast<LONG>(rect.offset_x + rect.width),
        static_cast<LONG>(rect.offset_y + rect.height),
    };
    command_list->RSSetViewports(1, &viewport);
    command_list->RSSetScissorRects(1, &scissor);
}

void clear_synthetic_marker(ID3D12GraphicsCommandList* commands,
    D3D12_CPU_DESCRIPTOR_HANDLE rtv, const D3D12ReprojectionView& view,
    UINT width, UINT height, const std::optional<OverlayPlacement>& marker,
    const float* colour = nullptr, float x_shift = 0.0F) noexcept {
    if (!marker) return; // No extra GPU work with diagnostics off.
    const auto& box = *marker;
    if (!finite(box.x) || !finite(box.y) || !finite(box.z) ||
        !finite(box.width) || !finite(box.height) || box.z >= -1.0e-5F ||
        box.width <= 0 || box.height <= 0) return;
    const auto rect = resolved_rect(view.image_rect, width, height);
    const float left = std::tan(view.fov.angle_left);
    const float right = std::tan(view.fov.angle_right);
    const float up = std::tan(view.fov.angle_up);
    const float down = std::tan(view.fov.angle_down);
    const float depth = -box.z;
    const float shifted = box.x + x_shift * box.width;
    const float x0 = ((shifted - box.width * 0.5F) / depth - left) / (right - left);
    const float x1 = ((shifted + box.width * 0.5F) / depth - left) / (right - left);
    const float y0 = ((box.y - box.height * 0.5F) / depth - up) / (down - up);
    const float y1 = ((box.y + box.height * 0.5F) / depth - up) / (down - up);
    if (!finite(x0) || !finite(x1) || !finite(y0) || !finite(y1)) return;
    const auto low = [](float a, float b, UINT offset, UINT extent) {
        return static_cast<LONG>(offset + std::floor(std::clamp(std::min(a, b), 0.0F, 1.0F) * extent));
    };
    const auto high = [](float a, float b, UINT offset, UINT extent) {
        return static_cast<LONG>(offset + std::ceil(std::clamp(std::max(a, b), 0.0F, 1.0F) * extent));
    };
    const D3D12_RECT mark{low(x0, x1, rect.offset_x, rect.width), low(y0, y1, rect.offset_y, rect.height),
                          high(x0, x1, rect.offset_x, rect.width), high(y0, y1, rect.offset_y, rect.height)};
    if (mark.left >= mark.right || mark.top >= mark.bottom) return;
    // Only the bridge-owned S render target is touched, AFTER interpolation.
    // It then follows the same fence, D3D11 publication and XR release as S.
    constexpr float purple[4]{0.75F, 0.0F, 1.0F, 1.0F};
    commands->ClearRenderTargetView(rtv, colour ? colour : purple, 1, &mark);
}



// A synthetic's target camera may be turned from B's, but it projects as B
// does: the same field of view into the same rectangle. That keeps the turn
// from the target into B a pure rotation, which the composition evaluates per
// pixel, and leaves the target where the runtime is told B's image lies.
[[nodiscard]] bool same_position(
    const Vec3& left,
    const Vec3& right) noexcept {
    const float delta_x = left.x - right.x;
    const float delta_y = left.y - right.y;
    const float delta_z = left.z - right.z;
    return delta_x * delta_x + delta_y * delta_y + delta_z * delta_z <=
           kPositionToleranceMeters * kPositionToleranceMeters;
}

[[nodiscard]] float quaternion_dot(
    const Quaternion& left,
    const Quaternion& right) noexcept {
    return left.x * right.x + left.y * right.y +
           left.z * right.z + left.w * right.w;
}

[[nodiscard]] bool same_orientation(
    Quaternion left,
    Quaternion right) noexcept {
    left = normalize(left);
    right = normalize(right);
    return std::abs(std::abs(quaternion_dot(left, right)) - 1.0F) <=
           kCameraTolerance;
}

[[nodiscard]] bool same_fov(
    const D3D12FieldOfView& left,
    const D3D12FieldOfView& right) noexcept {
    return std::abs(left.angle_left - right.angle_left) <= kCameraTolerance &&
           std::abs(left.angle_right - right.angle_right) <= kCameraTolerance &&
           std::abs(left.angle_up - right.angle_up) <= kCameraTolerance &&
           std::abs(left.angle_down - right.angle_down) <= kCameraTolerance;
}

[[nodiscard]] bool same_camera(
    const D3D12ReprojectionView& left,
    const D3D12ReprojectionView& right) noexcept {
    return same_position(left.pose.position, right.pose.position) &&
           same_orientation(left.pose.orientation, right.pose.orientation) &&
           same_fov(left.fov, right.fov) &&
           left.image_rect.offset_x == right.image_rect.offset_x &&
           left.image_rect.offset_y == right.image_rect.offset_y &&
           left.image_rect.width == right.image_rect.width &&
           left.image_rect.height == right.image_rect.height;
}

[[nodiscard]] bool same_projection(
    const D3D12ReprojectionView& left,
    const D3D12ReprojectionView& right) noexcept {
    return same_fov(left.fov, right.fov) &&
           left.image_rect.offset_x == right.image_rect.offset_x &&
           left.image_rect.offset_y == right.image_rect.offset_y &&
           left.image_rect.width == right.image_rect.width &&
           left.image_rect.height == right.image_rect.height;
}

[[nodiscard]] Quaternion multiply(
    const Quaternion& left,
    const Quaternion& right) noexcept {
    return {
        left.w * right.x + left.x * right.w +
            left.y * right.z - left.z * right.y,
        left.w * right.y - left.x * right.z +
            left.y * right.w + left.z * right.x,
        left.w * right.z + left.x * right.y -
            left.y * right.x + left.z * right.w,
        left.w * right.w - left.x * right.x -
            left.y * right.y - left.z * right.z,
    };
}

[[nodiscard]] std::array<float, 4> fov_tangents(
    const D3D12FieldOfView& fov) noexcept {
    return {
        std::tan(fov.angle_left),
        std::tan(fov.angle_right),
        std::tan(fov.angle_up),
        std::tan(fov.angle_down),
    };
}

[[nodiscard]] CameraMapping make_camera_mapping(
    const D3D12ReprojectionView& source,
    const D3D12ReprojectionView& target,
    UINT source_width,
    UINT source_height,
    UINT target_width,
    UINT target_height) noexcept {
    const Quaternion source_orientation = normalize(source.pose.orientation);
    const Quaternion target_orientation = normalize(target.pose.orientation);
    const Quaternion inverse_source{
        -source_orientation.x,
        -source_orientation.y,
        -source_orientation.z,
        source_orientation.w,
    };
    const Quaternion target_to_source =
        normalize(multiply(inverse_source, target_orientation));
    const D3D12ImageRect source_rect =
        resolved_rect(source.image_rect, source_width, source_height);
    const D3D12ImageRect target_rect =
        resolved_rect(target.image_rect, target_width, target_height);
    return {
        {
            target_to_source.x,
            target_to_source.y,
            target_to_source.z,
            target_to_source.w,
        },
        fov_tangents(source.fov),
        fov_tangents(target.fov),
        {
            static_cast<float>(source_rect.offset_x),
            static_cast<float>(source_rect.offset_y),
            static_cast<float>(source_rect.width),
            static_cast<float>(source_rect.height),
        },
        {
            static_cast<float>(target_rect.offset_x),
            static_cast<float>(target_rect.offset_y),
            static_cast<float>(target_rect.width),
            static_cast<float>(target_rect.height),
        },
    };
}

[[nodiscard]] CameraMapping make_camera_mapping(
    const D3D12ReprojectionView& source,
    const D3D12ReprojectionView& target,
    UINT width,
    UINT height) noexcept {
    return make_camera_mapping(
        source, target, width, height, width, height);
}

[[nodiscard]] std::array<float,4> target_to_current_rotation(const D3D12ReprojectionView& current, const D3D12ReprojectionView& target) noexcept {
    return make_camera_mapping(current,target,1,1).target_to_source_rotation;
}
[[nodiscard]] bool camera_turned(const std::array<float,4>& rotation) noexcept {
    return std::sqrt(rotation[0]*rotation[0]+rotation[1]*rotation[1]+rotation[2]*rotation[2]) > kSyntheticCameraMinimumTurn*0.5F;
}

}  // namespace

float usable_synthesis_fraction(float fraction, bool extrapolate) noexcept {
    if (!std::isfinite(fraction)) {
        return extrapolate ? 1.0F : 0.5F;
    }
    if (extrapolate) {
        return std::clamp(fraction, 1.0F, 3.0F);
    }
    return fraction > 0.05F && fraction < 0.95F ? fraction : 0.5F;
}

struct D3D12FrameSynthesizer::Impl {
    struct Destination {
        ComPtr<ID3D12Resource> resource;
        std::uint64_t fence_value{};
    };

    struct NvidiaEyeResources {
        ComPtr<ID3D12Resource> previous_input;
        ComPtr<ID3D12Resource> current_input;
        ComPtr<ID3D12Resource> flow;
        ComPtr<ID3D12Resource> cost;
        ComPtr<ID3D12Resource> backward_flow;
        ComPtr<ID3D12Resource> backward_cost;
        NvOFGPUBufferHandle previous_input_handle{};
        NvOFGPUBufferHandle current_input_handle{};
        NvOFGPUBufferHandle flow_handle{};
        NvOFGPUBufferHandle cost_handle{};
        NvOFGPUBufferHandle backward_flow_handle{};
        NvOFGPUBufferHandle backward_cost_handle{};
    };

    struct WorkSlot {
        // 0.2 V546: the eye-order measurement's verdict, read once the slot's
        // work has finished (reset_work_slot), and what it measured.
        ComPtr<ID3D12Resource> eye_order_readback;
        bool eye_order_pending{};
        std::uint32_t eye_order_eye{};
        std::uint64_t eye_order_assigned{};
        std::uint64_t eye_order_alternate{};
        // Each eye's depth rectangle, read at t11: four floats an eye.
        ComPtr<ID3D12Resource> depth_regions;
        float* depth_regions_mapped{};
        bool has_splat_descriptors{};
        std::array<std::array<float, 4>, kMaxReprojectionViews> fovea_uv_bounds{};
        std::array<bool, kMaxReprojectionViews> fovea_uv_valid{};
        std::array<int, kMaxReprojectionViews> fovea_physical_eye{};
        D3D12RamTiming<5> ram_gpu;
        UINT64 ram_source_identity{}, ram_source_serial{};
        bool ram_pair{};
        // Original snapshots read by R22 remain pinned until this slot's fence.
        std::shared_ptr<const DlssMotionVectorSet> guide_composer_inputs;
        std::vector<std::pair<ComPtr<ID3D12Fence>, std::uint64_t>> rife_guide_waits;
        bool rife_commands_before_generate{};
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> command_list;
        ComPtr<ID3D12CommandAllocator> rife_fallback_allocator;
        ComPtr<ID3D12GraphicsCommandList> rife_fallback_list;
        std::shared_ptr<D3D12NativeFrameResult> rife_result;
        ComPtr<ID3D12CommandAllocator> synthesis_allocator;
        ComPtr<ID3D12GraphicsCommandList> synthesis_command_list;
        // The bit-exact copy of B into the current output. Recorded apart from
        // the synthesis and submitted only once the synthetic frame has been
        // handed to the runtime, so it is not queued ahead of it.
        ComPtr<ID3D12CommandAllocator> current_copy_allocator;
        ComPtr<ID3D12GraphicsCommandList> current_copy_command_list;
        ComPtr<ID3D12CommandAllocator> timing_marker_allocator;
        ComPtr<ID3D12GraphicsCommandList> timing_marker_command_list;
        ComPtr<ID3D12DescriptorHeap> descriptor_heap;
        ComPtr<ID3D12DescriptorHeap> cinema_source_heap;
        // Keeps the Witcher scene-only XR image alive until this GPU slot's
        // recorded FSR copy has retired.
        ComPtr<ID3D12Resource> hudless_source;
        std::array<NvidiaEyeResources, kMaxReprojectionViews> nvidia_eyes;
        // One-shot registration fence value from create_nvidia_resources():
        // waited on before this slot's first pack, then cleared. Subsequent
        // frames already know this slot's OFA surfaces are idle because
        // acquire_work_slot() retired slot.fence_value.
        std::uint64_t nvidia_registration_fence_value{};
        D3D12NvidiaGpuTiming timing_metadata{};
        D3D12NvidiaGpuTiming cached_timing{};
        std::uint64_t fence_value{};
        UINT timing_query_base{};
        bool timing_pending{};
        bool timing_cached{};
        bool aer_streamed{},aer_early_copy{};
        bool separate_synthetic_ready{};
        bool optical_first_split{}; // later draws share the existing B-copy list
        // Existing captured images are already retained through the full fence.
        // Keep explicit CPU references for exceptional deferred-tail cleanup.
        std::array<ComPtr<ID3D12Resource>,2> cancel_history;
        std::uint64_t aer_first_fence{};
        bool omit_current_write{}; // per-recorded transaction, including RIFE fallback
        // Lazy per-slot scratch for Hybrid mouse cursor tracking/interpolation.
        ComPtr<ID3D12Resource> cursor_coarse_grid;
        ComPtr<ID3D12Resource> cursor_blobs_buffer;
        ComPtr<ID3D12Resource> cursor_track_buffer;
        ComPtr<ID3D12Resource> cursor_track_readback;
        const CursorTrackCpu* cursor_track_readback_mapped{};
        bool cursor_track_readback_pending{};
        float cursor_track_readback_dx{};
        float cursor_track_readback_dy{};
        std::array<float, kMaxReprojectionViews> cursor_track_rect_y{};
        std::array<float, kMaxReprojectionViews> cursor_track_rect_h{};
        D3D12_RESOURCE_STATES cursor_coarse_state{D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        D3D12_RESOURCE_STATES cursor_blobs_state{D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        D3D12_RESOURCE_STATES cursor_track_state{D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    };

    struct RollingSource {
        D3D12HistoryCaptureTicket ticket{};
        D3D12HistoryConsumerLease lease{};
        ComPtr<ID3D12Resource> resource;
        ComPtr<ID3D12Fence> producer_fence;
        std::array<D3D12ReprojectionView, kMaxReprojectionViews> views{};
        UINT view_count{};
        std::uint64_t last_use_fence_value{};
        std::shared_ptr<const DlssMotionVectorSet> motion_vectors;
        D3D12PresentationTransform presentation_transform{};

        [[nodiscard]] bool active() const noexcept {
            return lease.lease_serial != 0;
        }

        void clear() noexcept {
            ticket = {};
            lease = {};
            resource.Reset();
            producer_fence.Reset();
            views = {};
            view_count = 0;
            last_use_fence_value = 0;
            motion_vectors.reset();
            presentation_transform = {};
        }
    };



    std::unique_ptr<D3D12Rife> rife;
    std::unique_ptr<RifeDependencyTiming> rife_dependency_timing;
    struct RifePair {
        ComPtr<ID3D12Resource> a,b;
        std::array<ComPtr<ID3D12Resource>,5> out;
        std::array<D3D12ReprojectionView,2> av{},bv{};
        std::array<std::array<D3D12ReprojectionView,2>,5> tv{};
        std::array<std::array<std::array<float,4>,2>,5> ar{},br{};
        std::array<float,5> fractions{};
        std::shared_ptr<const DlssMotionVectorSet> guides;
        UINT count{},outputs{1};bool pending{};
    } rife_pair;
    struct RifeWork {
        RifePair pair;
        D3D12SynthesisInputs inputs;
        std::shared_ptr<const DlssMotionVectorSet> guide_composer_inputs;
        std::vector<std::pair<ComPtr<ID3D12Fence>, std::uint64_t>> guide_waits;
        std::array<ComPtr<ID3D12Resource>,2> sources;
        ComPtr<ID3D12GraphicsCommandList> commands,copy,fallback;
        std::shared_ptr<D3D12NativeFrameResult> result;
        std::uint64_t value{},serial{};
        UINT timing_base{};
        float fraction{.5F};
        bool commands_before_rife{};
    };
    std::mutex rife_work_mutex;
    std::condition_variable rife_work_changed;
    std::deque<RifeWork> rife_work;
    std::thread rife_thread;
    bool rife_stopping{};
    std::atomic<HRESULT> rife_error{S_OK};
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    // Session transport queue survives method changes. An asynchronous RIFE
    // eye owns a private submission queue, never the next method's transport.
    ComPtr<ID3D12CommandQueue> input_queue;
    bool isolated_submission_queue{};
    std::shared_ptr<D3D12SwapchainHistory> history;
    std::vector<Destination> current_destinations;
    std::vector<Destination> synthetic_destinations;
    static_assert(kWorkSlotCount <= D3D12GuideComposer::kSlots);
    D3D12GuideComposer guide_composer;
    bool guide_composer_tried{}, guide_composer_ready{};
    std::array<WorkSlot, kWorkSlotCount> work_slots;
    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    UINT current_rtv_base{};
    ComPtr<ID3D12RootSignature> root_signature;
    ComPtr<ID3D12RootSignature> fsr_cinema_root_signature;
    UINT pipeline_node_mask{};
    ComPtr<ID3D12RootSignature> cursor_fix_root_signature;
    ComPtr<ID3D12PipelineState> cursor_fix_detect_pipeline;
    ComPtr<ID3D12PipelineState> cursor_fix_blobs_pipeline;
    ComPtr<ID3D12PipelineState> cursor_fix_match_pipeline;
    ComPtr<ID3D12PipelineState> cursor_fix_apply_pipeline;
    bool cursor_fix_pipelines_tried{};
    POINT last_os_cursor_pos{};
    bool has_last_os_cursor_pos{};
    bool cursor_fix_logged_active{};
    std::uint64_t last_cursor_diag_log_ms{};
    std::array<std::array<float, 2>, kMaxReprojectionViews> last_cursor_pos{};
    std::array<std::uint64_t, kMaxReprojectionViews> last_cursor_pos_ms{};
    ComPtr<ID3D12PipelineState> pack_pipeline;
    ComPtr<ID3D12PipelineState> graphics_pipeline;
    ComPtr<ID3D12PipelineState> game_motion_graphics_pipeline;
    ComPtr<ID3D12PipelineState> fsr_reprojection_pipeline;
    ComPtr<ID3D12PipelineState> fsr_post_hud_pipeline;
    ComPtr<ID3D12PipelineState> fsr_cinema_panel_pipeline;
    ComPtr<ID3D12PipelineState> cinema_flatten_pipeline;
    ComPtr<ID3D12Resource> cinema_flat_color;
    ComPtr<ID3D12DescriptorHeap> cinema_flat_rtv_heap;
    ComPtr<ID3D12PipelineState> hybrid_graphics_pipeline;
    ComPtr<ID3D12PipelineState> hybrid_depth_graphics_pipeline;
    ComPtr<ID3D12PipelineState> hybrid_foveated_graphics_pipeline;
    ComPtr<ID3D12PipelineState> hybrid_pack_pipeline;
    // Hybrid with NVIDIA's flow, chosen as the NVIDIA pipelines below are.
    ComPtr<ID3D12PipelineState> hybrid_nvidia_graphics_pipeline;
    ComPtr<ID3D12PipelineState> hybrid_nvidia_depth_graphics_pipeline;
    ComPtr<ID3D12PipelineState> hybrid_nvidia_foveated_graphics_pipeline;
    ComPtr<ID3D12PipelineState> hybrid_nvidia_bidirectional_graphics_pipeline;
    ComPtr<ID3D12PipelineState> hybrid_nvidia_bidirectional_depth_graphics_pipeline;
    ComPtr<ID3D12PipelineState> hybrid_nvidia_bidirectional_foveated_graphics_pipeline;
    // The last recorded pair composed NVIDIA's flow with the game's vectors.
    bool hybrid_guides_used{};
    ComPtr<ID3D12PipelineState> depth_splat_clear_pipeline;
    ComPtr<ID3D12PipelineState> depth_splat_build_pipeline;
    std::array<std::atomic<std::uint64_t>, kMaxReprojectionViews> depth_splat_recorded{};
    // Hybrid's depth search: one midpoint splat (0.2 V555) and precomputed
    // 1-bit silhouette-graze mask (R8_UINT) shared across work slots on the
    // single FIFO synthesis queue (like still_mask), cutting 3x scratch to 1x.
    ComPtr<ID3D12Resource> depth_splat;
    UINT depth_splat_width{}, depth_splat_height{}, depth_splat_slices{};
    D3D12_RESOURCE_STATES depth_splat_state{D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    ComPtr<ID3D12Resource> graze_mask;
    UINT graze_mask_width{}, graze_mask_height{}, graze_mask_slices{};
    D3D12_RESOURCE_STATES graze_mask_state{D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    struct RetiredSplatResource {
        ComPtr<ID3D12Resource> resource;
        std::uint64_t fence_value{};
    };
    std::vector<RetiredSplatResource> retired_splat_resources;
    // 0.2 V546: the eye-order measurement and its verdict, copied into the
    // slot's eye_order_readback.
    ComPtr<ID3D12PipelineState> eye_order_clear_pipeline;
    ComPtr<ID3D12PipelineState> eye_order_measure_pipeline;
    ComPtr<ID3D12Resource> eye_order_verdict;
    ComPtr<ID3D12PipelineState> still_mask_build_pipeline;
    ComPtr<ID3D12PipelineState> still_mask_dilate_pipeline;
    ComPtr<ID3D12PipelineState> still_mask_coarse_pipeline;
    ComPtr<ID3D12PipelineState> still_mask_global_pipeline;
    int still_mask_supported{-1};
    std::atomic<std::uint64_t> still_mask_recorded{};
    // The still mask itself, one for the synthesizer rather than per slot: a
    // texel's age runs from pair to pair, whichever slot records them.
    ComPtr<ID3D12Resource> still_mask;
    UINT still_mask_width{};
    UINT still_mask_height{};
    UINT still_mask_slices{};
    D3D12_RESOURCE_STATES still_mask_state{D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
    UINT still_mask_parity{};
    ComPtr<ID3D12PipelineState> nvidia_pack_pipeline;
    ComPtr<ID3D12PipelineState> nvidia_luma_pack_pipeline;
    ComPtr<ID3D12PipelineState> hybrid_nvidia_pack_pipeline;
    ComPtr<ID3D12PipelineState> hybrid_nvidia_luma_pack_pipeline;
    DXGI_FORMAT nvidia_input_format{DXGI_FORMAT_B8G8R8A8_UNORM};
    ComPtr<ID3D12PipelineState> nvidia_graphics_pipeline;
    ComPtr<ID3D12PipelineState> nvidia_bidirectional_graphics_pipeline;
    ComPtr<ID3D12Resource> packed_color;
    ComPtr<ID3D12Resource> optical_flow_vector;
    ComPtr<ID3D12Resource> optical_flow_scene_change;
    std::vector<std::byte> ffx_scratch;
    FfxOpticalflowContext ffx_context{};
    HMODULE nvidia_module{};
    NV_OF_D3D12_API_FUNCTION_LIST nvidia_api{};
    std::array<NvOFHandle, kMaxReprojectionViews> nvidia_contexts{};
    UINT nvidia_context_count{1};
    bool nvidia_shared_context{};
    UINT nvidia_per_eye_packed_height{};
    ComPtr<ID3D12Fence> fence;
    // Each upstream queue owns its own monotonic timeline. Two queues must
    // never Signal the same fence: reverse execution can rewind its value.
    struct AcquireTimeline {
        ComPtr<ID3D12CommandQueue> producer;
        ComPtr<ID3D12Fence> fence;
        std::uint64_t next{1};
    };
    std::array<AcquireTimeline,2> acquire_timelines;
    ComPtr<ID3D12Fence> drain_fence; // signalled only by our own queue at teardown
    [[nodiscard]] D3D12SynthesisInputs submission_inputs(const RollingSource& first,
        const RollingSource* second=nullptr) const noexcept {
        D3D12SynthesisInputs result;
        result.captured=true;
        result.dependencies[0]={first.producer_fence,first.ticket.fence_value};
        if(second) result.dependencies[1]={second->producer_fence,second->ticket.fence_value};
        for(std::size_t i=0;i<acquire_timelines.size();++i) {
            const auto& proof=acquire_timelines[i];
            if(proof.next>1)result.dependencies[2+i]={proof.fence,proof.next-1};
        }
        return result;
    }

    ComPtr<ID3D12Fence> nvidia_fence;
    std::array<ComPtr<ID3D12Fence>, kMaxReprojectionViews> nvidia_eye_fences;
    ComPtr<ID3D12QueryHeap> nvidia_timestamp_heap;
    // Maps GPU ticks onto QueryPerformanceCounter, sampled once when the
    // heap is created. Without it a timestamp is only a duration; with it
    // it is a moment that can be compared to when the frame was submitted.
    std::uint64_t calibration_gpu_ticks{};
    std::uint64_t calibration_qpc_ticks{};
    std::uint64_t qpc_frequency{};
    ComPtr<ID3D12Resource> nvidia_timestamp_readback;
    HANDLE fence_event{};
    RollingSource previous;
    RollingSource untracked_source;
    D3D12_RESOURCE_DESC image_description{};
    DXGI_FORMAT view_format{DXGI_FORMAT_UNKNOWN};
    D3D12_RESOURCE_STATES release_state{};
    UINT descriptor_increment{};
    UINT rtv_increment{};
    UINT packed_width{};
    UINT packed_height{};
    UINT packed_eye_stride{};
    UINT flow_width{};
    UINT flow_height{};
    UINT flow_block_size{};
    std::uint64_t next_fence_value{1};
    std::uint64_t last_submitted_fence_value{};
    // Set by each submit_pair from the interval its two captures span. Half
    // is only correct when the application runs at exactly half the display
    // rate; away from that the synthetic belongs somewhere else between them.
    float synthetic_fraction{0.5F};
    static constexpr UINT kMaxSyntheticOutputs = 5U;
    std::optional<D3D12ExtraSynthetic> extra_output;
    UINT synthetic_output_count() const noexcept {
        if (!extra_output) return 1U;
        if (extra_output->third_destination_index == UINT32_MAX) return 2U;
        if (extra_output->fourth_destination_index == UINT32_MAX) return 3U;
        if (extra_output->fifth_destination_index == UINT32_MAX) return 4U;
        return 5U;
    }
    UINT synthetic_output_destination(UINT output, UINT first) const noexcept {
        switch (output) {
        case 0U: return first;
        case 1U: return extra_output->destination_index;
        case 2U: return extra_output->third_destination_index;
        case 3U: return extra_output->fourth_destination_index;
        case 4U: return extra_output->fifth_destination_index;
        default: return first;
        }
    }
    // Each synthetic output's target camera, per view, as the rotation from
    // it into the current capture's camera; set by every submit_pair beside
    // the fractions. An output whose camera is B's in every view is drawn
    // exactly as before, without the flag.
    std::array<std::array<std::array<float, 4>, kMaxReprojectionViews>, kMaxSyntheticOutputs>
        synthetic_camera_rotations{};
    std::array<bool, kMaxSyntheticOutputs> synthetic_camera_turned{};
    bool synthetic_camera_requested{}, fsr_pair_in_target_camera{};

    // Sets one composition draw's synthetic camera: the flag, and the rotation
    // from the output's camera into B's in the other view's mapping, which a
    // view's composition never reads for anything else - the pack, which
    // reads both, has drawn by then. The caller restores the pair's mappings
    // before each draw. A one-view resource's other mapping is unused anyway.
    void apply_synthetic_camera(
        SynthesisParameters& parameters,
        UINT output,
        UINT view_index) const noexcept {
        const bool turned = synthetic_camera_turned[output];
        parameters.synthesis_flags =
            (parameters.synthesis_flags & ~kSyntheticCameraFlag) |
            (turned ? kSyntheticCameraFlag : 0U);
        if (turned) {
            parameters.previous_mappings[1U - std::min(view_index, 1U)]
                .target_to_source_rotation =
                synthetic_camera_rotations[output][std::min(view_index, kMaxReprojectionViews - 1U)];
        }
    }

    float synthetic_output_fraction(UINT output) const noexcept {
        switch (output) {
        case 0U: return synthetic_fraction;
        case 1U: return extra_output->interpolation_fraction;
        case 2U: return extra_output->third_fraction;
        case 3U: return extra_output->fourth_fraction;
        case 4U: return extra_output->fifth_fraction;
        default: return synthetic_fraction;
        }
    }
    // The work slot whose current copy has been recorded and closed but not
    // yet submitted, and the fence value that submission will signal. The
    // slot cannot be recycled and the history lease cannot retire until it
    // has, so every entry point that needs either flushes first.
    static constexpr std::uint32_t kNoPendingCopy =
        std::numeric_limits<std::uint32_t>::max();
    std::uint32_t pending_copy_slot{kNoPendingCopy};
    std::uint64_t pending_copy_fence_value{};
    // The value the most recent submission signalled once the synthetic's
    // pixels existed, as opposed to the value the whole pair completes at.
    std::uint64_t last_synthetic_fence_value{};
    std::array<std::uint64_t, 2> last_fsr_context_fence_values{};
    std::uint64_t next_nvidia_fence_value{1};
    std::uint64_t last_nvidia_fence_value{};
    std::array<std::uint64_t, kMaxReprojectionViews> next_nvidia_eye_fence_values{1, 1};
    std::array<std::uint64_t, kMaxReprojectionViews> last_nvidia_eye_fence_values{};
    std::uint64_t fsr_eye_diagnostic_pair{};
    std::uint64_t fsr_hudless_diagnostic_pair{};
    std::uint64_t nvidia_timestamp_frequency{};
    std::uint32_t next_work_slot{};
    std::uint32_t next_timing_slot{};
    D3D12OpticalFlowBackend backend{D3D12OpticalFlowBackend::fidelity_fx};
    bool ofr_paired{true};
    D3D12NvidiaOpticalFlowOptions nvidia_options{};
    D3D12FrameGenerationMode generation_mode{D3D12FrameGenerationMode::ofxr};
    std::unique_ptr<D3D12NativeDlssG> native_dlss;
    bool native_pair_generated{};
    // Full projection and anchored Cinema use different FSR display domains.
    // Keep their contexts and temporal histories physically independent: the
    // Witcher can alternate both domains within a few OpenXR frames.
    std::array<std::unique_ptr<D3D12FsrFrameGenerator>, 2>
        fsr_frame_generators;
    bool synthesis_enabled{};
    bool flow_resources_deferred{};
    bool copy_resources_retired{};
    bool requested_gpu_timing{};
    bool completion_unknown{};
    std::array<bool, 2> fsr_context_reset_pending{};
    std::uint32_t active_fsr_domain{};
    bool recording_uses_fsr_context{};
    bool fsr_stale_guide_gap{};
    bool ffx_context_created{};
    bool flow_output_consumed{};
    bool fidelityfx_packed_readable{};
    bool flat_panel{};
    bool nvidia_gpu_timing_enabled{};
    bool allow_luke_guide_device_alias{};
    ~Impl() {
        stop_rife_work(); // queued CPU work must drain before the GPU tail proof
        // Nothing outside this object waits on the synthesis queue. Its work
        // writes into the slot command allocators and reads the history
        // slots, so releasing them with submissions still in flight is a
        // use-after-free - which the debug layer reports at destruction
        // rather than where it happened. When the synthesis runs on the
        // application's queue the application drains it; on a queue of the
        // layer's own, nobody does.
        //
        // Signal a fresh value rather than waiting on the tracked one. A
        // deferred current copy that was never flushed has already reserved
        // last_submitted_fence_value, and nothing will ever signal it, so
        // waiting there would hang instead of draining. A private drain fence
        // cannot overwrite any upstream queue's acquire timeline.
        if (!copy_resources_retired && queue != nullptr && drain_fence != nullptr &&
            fence_event != nullptr) {
            if (SUCCEEDED(queue->Signal(drain_fence.Get(), 1))) {
                static_cast<void>(wait_for_fence(drain_fence.Get(), 1));
            }
        }
        if (ffx_context_created) {
            static_cast<void>(ffxOpticalflowContextDestroy(&ffx_context));
        }
        if (nvidia_fence != nullptr && last_nvidia_fence_value != 0) {
            static_cast<void>(wait_for_fence(
                nvidia_fence.Get(),
                last_nvidia_fence_value));
        }
        for (UINT eye_index = 1; eye_index < kMaxReprojectionViews; ++eye_index) {
            if (nvidia_eye_fences[eye_index] != nullptr &&
                last_nvidia_eye_fence_values[eye_index] != 0) {
                static_cast<void>(wait_for_fence(
                    nvidia_eye_fences[eye_index].Get(),
                    last_nvidia_eye_fence_values[eye_index]));
            }
        }
        if (nvidia_api.nvOFUnregisterResourceD3D12 != nullptr) {
            for (WorkSlot& slot : work_slots) {
                for (NvidiaEyeResources& eye : slot.nvidia_eyes) {
                    const std::array<NvOFGPUBufferHandle*, 6> handles{
                        &eye.backward_cost_handle,
                        &eye.backward_flow_handle,
                        &eye.cost_handle,
                        &eye.flow_handle,
                        &eye.current_input_handle,
                        &eye.previous_input_handle,
                    };
                    for (NvOFGPUBufferHandle* handle : handles) {
                        if (*handle == nullptr) {
                            continue;
                        }
                        NV_OF_UNREGISTER_RESOURCE_PARAMS_D3D12 parameters{};
                        parameters.hOFGpuBuffer = *handle;
                        static_cast<void>(
                            nvidia_api.nvOFUnregisterResourceD3D12(&parameters));
                        *handle = nullptr;
                    }
                }
            }
        }
        for (WorkSlot& slot : work_slots) {
            for (NvidiaEyeResources& eye : slot.nvidia_eyes) {
                eye.backward_cost.Reset();
                eye.backward_flow.Reset();
                eye.cost.Reset();
                eye.flow.Reset();
                eye.current_input.Reset();
                eye.previous_input.Reset();
            }
        }
        if (nvidia_api.nvOFDestroy != nullptr) {
            for (NvOFHandle& context : nvidia_contexts) {
                if (context == nullptr) {
                    continue;
                }
                static_cast<void>(nvidia_api.nvOFDestroy(context));
                context = nullptr;
            }
        }
        if (nvidia_module != nullptr) {
            FreeLibrary(nvidia_module);
            nvidia_module = nullptr;
        }
        if (fence_event != nullptr) {
            CloseHandle(fence_event);
        }
    }

    [[nodiscard]] bool ensure_cursor_fix_pipelines() noexcept {
        if (cursor_fix_root_signature && cursor_fix_detect_pipeline &&
            cursor_fix_blobs_pipeline && cursor_fix_match_pipeline &&
            cursor_fix_apply_pipeline) {
            return true;
        }
        if (cursor_fix_pipelines_tried) {
            return false;
        }
        cursor_fix_pipelines_tried = true;
        auto reset_all = [&]() noexcept {
            cursor_fix_apply_pipeline.Reset();
            cursor_fix_match_pipeline.Reset();
            cursor_fix_blobs_pipeline.Reset();
            cursor_fix_detect_pipeline.Reset();
            cursor_fix_root_signature.Reset();
        };

        D3D12_DESCRIPTOR_RANGE cursor_srv_range{};
        cursor_srv_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        cursor_srv_range.NumDescriptors = kCursorFixSrvCount;
        cursor_srv_range.BaseShaderRegister = 0;
        cursor_srv_range.OffsetInDescriptorsFromTableStart = 0;
        D3D12_DESCRIPTOR_RANGE cursor_uav_range{};
        cursor_uav_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        cursor_uav_range.NumDescriptors = kCursorFixUavCount;
        cursor_uav_range.BaseShaderRegister = 0;
        cursor_uav_range.OffsetInDescriptorsFromTableStart = 0;
        std::array<D3D12_ROOT_PARAMETER, 3> cursor_params{};
        cursor_params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        cursor_params[0].DescriptorTable = {1, &cursor_srv_range};
        cursor_params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        cursor_params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        cursor_params[1].DescriptorTable = {1, &cursor_uav_range};
        cursor_params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        cursor_params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        cursor_params[2].Constants.ShaderRegister = 0;
        cursor_params[2].Constants.Num32BitValues = kCursorFixConstantCount;
        cursor_params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_STATIC_SAMPLER_DESC cursor_sampler{};
        cursor_sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        cursor_sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        cursor_sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        cursor_sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        cursor_sampler.MaxAnisotropy = 1;
        cursor_sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        cursor_sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
        cursor_sampler.MinLOD = 0.0F;
        cursor_sampler.MaxLOD = D3D12_FLOAT32_MAX;
        cursor_sampler.ShaderRegister = 0;
        cursor_sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC cursor_root_desc{};
        cursor_root_desc.NumParameters = static_cast<UINT>(cursor_params.size());
        cursor_root_desc.pParameters = cursor_params.data();
        cursor_root_desc.NumStaticSamplers = 1;
        cursor_root_desc.pStaticSamplers = &cursor_sampler;
        cursor_root_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        ComPtr<ID3DBlob> serialized;
        ComPtr<ID3DBlob> error;
        HRESULT result = D3D12SerializeRootSignature(
            &cursor_root_desc,
            D3D_ROOT_SIGNATURE_VERSION_1,
            serialized.GetAddressOf(),
            error.GetAddressOf());
        if (FAILED(result)) {
            reset_all();
            return false;
        }
        result = device->CreateRootSignature(
            pipeline_node_mask,
            serialized->GetBufferPointer(),
            serialized->GetBufferSize(),
            IID_PPV_ARGS(cursor_fix_root_signature.GetAddressOf()));
        if (FAILED(result)) {
            reset_all();
            return false;
        }

        D3D12_COMPUTE_PIPELINE_STATE_DESC cursor_cs{};
        cursor_cs.pRootSignature = cursor_fix_root_signature.Get();
        cursor_cs.NodeMask = pipeline_node_mask;
        cursor_cs.CS = {g_xrfg_cursor_fix_detect_shader, sizeof(g_xrfg_cursor_fix_detect_shader)};
        result = device->CreateComputePipelineState(&cursor_cs,
            IID_PPV_ARGS(cursor_fix_detect_pipeline.GetAddressOf()));
        if (FAILED(result)) {
            reset_all();
            return false;
        }
        cursor_cs.CS = {g_xrfg_cursor_fix_blobs_shader, sizeof(g_xrfg_cursor_fix_blobs_shader)};
        result = device->CreateComputePipelineState(&cursor_cs,
            IID_PPV_ARGS(cursor_fix_blobs_pipeline.GetAddressOf()));
        if (FAILED(result)) {
            reset_all();
            return false;
        }
        cursor_cs.CS = {g_xrfg_cursor_fix_match_shader, sizeof(g_xrfg_cursor_fix_match_shader)};
        result = device->CreateComputePipelineState(&cursor_cs,
            IID_PPV_ARGS(cursor_fix_match_pipeline.GetAddressOf()));
        if (FAILED(result)) {
            reset_all();
            return false;
        }

        D3D12_GRAPHICS_PIPELINE_STATE_DESC cursor_gfx{};
        cursor_gfx.pRootSignature = cursor_fix_root_signature.Get();
        cursor_gfx.VS = {g_xrfg_cursor_fix_apply_vs_shader, sizeof(g_xrfg_cursor_fix_apply_vs_shader)};
        cursor_gfx.PS = {g_xrfg_cursor_fix_apply_ps_shader, sizeof(g_xrfg_cursor_fix_apply_ps_shader)};
        cursor_gfx.BlendState.AlphaToCoverageEnable = FALSE;
        cursor_gfx.BlendState.IndependentBlendEnable = FALSE;
        auto& cb = cursor_gfx.BlendState.RenderTarget[0];
        cb.BlendEnable = TRUE;
        cb.LogicOpEnable = FALSE;
        cb.SrcBlend = D3D12_BLEND_SRC_ALPHA;
        cb.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        cb.BlendOp = D3D12_BLEND_OP_ADD;
        cb.SrcBlendAlpha = D3D12_BLEND_ZERO;
        cb.DestBlendAlpha = D3D12_BLEND_ONE;
        cb.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        cb.LogicOp = D3D12_LOGIC_OP_NOOP;
        cb.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        cursor_gfx.SampleMask = std::numeric_limits<UINT>::max();
        cursor_gfx.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        cursor_gfx.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        cursor_gfx.RasterizerState.FrontCounterClockwise = FALSE;
        cursor_gfx.RasterizerState.DepthClipEnable = TRUE;
        cursor_gfx.DepthStencilState.DepthEnable = FALSE;
        cursor_gfx.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        cursor_gfx.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        cursor_gfx.DepthStencilState.StencilEnable = FALSE;
        cursor_gfx.InputLayout = {nullptr, 0};
        cursor_gfx.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
        cursor_gfx.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        cursor_gfx.NumRenderTargets = 1;
        cursor_gfx.RTVFormats[0] = view_format;
        cursor_gfx.DSVFormat = DXGI_FORMAT_UNKNOWN;
        cursor_gfx.SampleDesc.Count = 1;
        cursor_gfx.SampleDesc.Quality = 0;
        cursor_gfx.NodeMask = pipeline_node_mask;
        result = device->CreateGraphicsPipelineState(&cursor_gfx,
            IID_PPV_ARGS(cursor_fix_apply_pipeline.GetAddressOf()));
        if (FAILED(result)) {
            reset_all();
            return false;
        }
        return true;
    }

    [[nodiscard]] HRESULT create_root_signature_and_pipelines(UINT node_mask) noexcept {
        pipeline_node_mask = node_mask;
        const bool nvidia_backend = backend == D3D12OpticalFlowBackend::nvidia;
        const bool ffx_backend = backend == D3D12OpticalFlowBackend::fidelity_fx;
        std::array<D3D12_DESCRIPTOR_RANGE, 2> ranges{};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[0].NumDescriptors = kSrvDescriptorCount;
        ranges[0].BaseShaderRegister = 0;
        ranges[0].RegisterSpace = 0;
        ranges[0].OffsetInDescriptorsFromTableStart = 0;
        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        ranges[1].NumDescriptors = kUavDescriptorCount;
        ranges[1].BaseShaderRegister = 0;
        ranges[1].RegisterSpace = 0;
        ranges[1].OffsetInDescriptorsFromTableStart = 0;

        std::array<D3D12_ROOT_PARAMETER, 3> parameters{};
        parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[0].DescriptorTable.NumDescriptorRanges = 1;
        parameters[0].DescriptorTable.pDescriptorRanges = &ranges[0];
        parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[1].DescriptorTable.NumDescriptorRanges = 1;
        parameters[1].DescriptorTable.pDescriptorRanges = &ranges[1];
        parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        parameters[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        parameters[2].Constants.ShaderRegister = 0;
        parameters[2].Constants.RegisterSpace = 0;
        parameters[2].Constants.Num32BitValues = kSynthesisConstantCount;
        parameters[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_ROOT_SIGNATURE_DESC root_description{};
        root_description.NumParameters = static_cast<UINT>(parameters.size());
        root_description.pParameters = parameters.data();
        // Restore 0.2's hardware colour filtering for Hybrid. A static
        // sampler needs neither a sampler heap nor another root DWORD.
        D3D12_STATIC_SAMPLER_DESC linear_clamp{};
        linear_clamp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        linear_clamp.AddressU = linear_clamp.AddressV = linear_clamp.AddressW =
            D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        linear_clamp.MaxAnisotropy = 1;
        linear_clamp.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        linear_clamp.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
        linear_clamp.MinLOD = linear_clamp.MaxLOD = 0;
        linear_clamp.ShaderRegister = 0;
        linear_clamp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        root_description.NumStaticSamplers = 1;
        root_description.pStaticSamplers = &linear_clamp;
        root_description.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;

        ComPtr<ID3DBlob> serialized;
        ComPtr<ID3DBlob> error;
        HRESULT result = D3D12SerializeRootSignature(
            &root_description,
            D3D_ROOT_SIGNATURE_VERSION_1,
            serialized.GetAddressOf(),
            error.GetAddressOf());
        if (FAILED(result)) {
            return result;
        }
        result = device->CreateRootSignature(
            node_mask,
            serialized->GetBufferPointer(),
            serialized->GetBufferSize(),
            IID_PPV_ARGS(root_signature.GetAddressOf()));
        if (FAILED(result)) {
            return result;
        }

        D3D12_DESCRIPTOR_RANGE cinema_range{};
        cinema_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        cinema_range.NumDescriptors = 1;
        cinema_range.BaseShaderRegister = 0;
        cinema_range.OffsetInDescriptorsFromTableStart = 0;
        std::array<D3D12_ROOT_PARAMETER, 2> cinema_parameters{};
        cinema_parameters[0].ParameterType =
            D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        cinema_parameters[0].DescriptorTable = {1, &cinema_range};
        cinema_parameters[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        cinema_parameters[1].ParameterType =
            D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        cinema_parameters[1].Constants.ShaderRegister = 0;
        cinema_parameters[1].Constants.Num32BitValues =
            kFsrCinemaPanelConstantCount;
        cinema_parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_STATIC_SAMPLER_DESC cinema_sampler{};
        cinema_sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        cinema_sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        cinema_sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        cinema_sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        cinema_sampler.MaxAnisotropy = 1;
        cinema_sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        cinema_sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
        cinema_sampler.MinLOD = 0.0F;
        cinema_sampler.MaxLOD = D3D12_FLOAT32_MAX;
        cinema_sampler.ShaderRegister = 0;
        cinema_sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC cinema_root_description{};
        cinema_root_description.NumParameters =
            static_cast<UINT>(cinema_parameters.size());
        cinema_root_description.pParameters = cinema_parameters.data();
        cinema_root_description.NumStaticSamplers = 1;
        cinema_root_description.pStaticSamplers = &cinema_sampler;
        cinema_root_description.Flags =
            D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        serialized.Reset();
        error.Reset();
        result = D3D12SerializeRootSignature(
            &cinema_root_description,
            D3D_ROOT_SIGNATURE_VERSION_1,
            serialized.GetAddressOf(),
            error.GetAddressOf());
        if (FAILED(result)) return result;
        result = device->CreateRootSignature(
            node_mask,
            serialized->GetBufferPointer(),
            serialized->GetBufferSize(),
            IID_PPV_ARGS(fsr_cinema_root_signature.GetAddressOf()));
        if (FAILED(result)) return result;

        D3D12_COMPUTE_PIPELINE_STATE_DESC compute_description{};
        compute_description.pRootSignature = root_signature.Get();
        compute_description.NodeMask = node_mask;
        if (ffx_backend && !nvidia_options.hybrid) {
            compute_description.CS = {
                g_xrfg_pack_flow_input_shader,
                sizeof(g_xrfg_pack_flow_input_shader),
            };
            result = device->CreateComputePipelineState(
                &compute_description,
                IID_PPV_ARGS(pack_pipeline.GetAddressOf()));
            if (FAILED(result)) {
                return result;
            }
        }

        if (nvidia_backend && !nvidia_options.hybrid) {
            compute_description.CS = {
                g_xrfg_nvidia_pack_flow_input_shader,
                sizeof(g_xrfg_nvidia_pack_flow_input_shader),
            };
            result = device->CreateComputePipelineState(
                &compute_description,
                IID_PPV_ARGS(nvidia_pack_pipeline.GetAddressOf()));
            if (FAILED(result)) {
                return result;
            }

            compute_description.CS = {g_xrfg_nvidia_pack_luma_input_shader,
                sizeof(g_xrfg_nvidia_pack_luma_input_shader)};
            result = device->CreateComputePipelineState(&compute_description,
                IID_PPV_ARGS(nvidia_luma_pack_pipeline.GetAddressOf()));
            if (FAILED(result)) return result;
        }

        if (nvidia_backend && nvidia_options.hybrid) {
            compute_description.CS = {g_xrfg_hybrid_nvidia_pack_flow_input_shader,
                sizeof(g_xrfg_hybrid_nvidia_pack_flow_input_shader)};
            result = device->CreateComputePipelineState(&compute_description,
                IID_PPV_ARGS(hybrid_nvidia_pack_pipeline.GetAddressOf()));
            if (FAILED(result)) return result;

            compute_description.CS = {g_xrfg_hybrid_nvidia_pack_luma_input_shader,
                sizeof(g_xrfg_hybrid_nvidia_pack_luma_input_shader)};
            result = device->CreateComputePipelineState(&compute_description,
                IID_PPV_ARGS(hybrid_nvidia_luma_pack_pipeline.GetAddressOf()));
            if (FAILED(result)) return result;
        }

        D3D12_GRAPHICS_PIPELINE_STATE_DESC graphics_description{};
        graphics_description.pRootSignature = root_signature.Get();
        graphics_description.VS = {
            g_xrfg_fullscreen_vertex_shader,
            sizeof(g_xrfg_fullscreen_vertex_shader),
        };
        graphics_description.PS = {
            g_xrfg_synthesize_midpoint_pixel_shader,
            sizeof(g_xrfg_synthesize_midpoint_pixel_shader),
        };
        graphics_description.BlendState.AlphaToCoverageEnable = FALSE;
        graphics_description.BlendState.IndependentBlendEnable = FALSE;
        D3D12_RENDER_TARGET_BLEND_DESC& target_blend =
            graphics_description.BlendState.RenderTarget[0];
        target_blend.BlendEnable = FALSE;
        target_blend.LogicOpEnable = FALSE;
        target_blend.SrcBlend = D3D12_BLEND_ONE;
        target_blend.DestBlend = D3D12_BLEND_ZERO;
        target_blend.BlendOp = D3D12_BLEND_OP_ADD;
        target_blend.SrcBlendAlpha = D3D12_BLEND_ONE;
        target_blend.DestBlendAlpha = D3D12_BLEND_ZERO;
        target_blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        target_blend.LogicOp = D3D12_LOGIC_OP_NOOP;
        target_blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        graphics_description.SampleMask = std::numeric_limits<UINT>::max();
        graphics_description.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        graphics_description.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        graphics_description.RasterizerState.FrontCounterClockwise = FALSE;
        graphics_description.RasterizerState.DepthBias = D3D12_DEFAULT_DEPTH_BIAS;
        graphics_description.RasterizerState.DepthBiasClamp = D3D12_DEFAULT_DEPTH_BIAS_CLAMP;
        graphics_description.RasterizerState.SlopeScaledDepthBias =
            D3D12_DEFAULT_SLOPE_SCALED_DEPTH_BIAS;
        graphics_description.RasterizerState.DepthClipEnable = TRUE;
        graphics_description.RasterizerState.MultisampleEnable = FALSE;
        graphics_description.RasterizerState.AntialiasedLineEnable = FALSE;
        graphics_description.RasterizerState.ForcedSampleCount = 0;
        graphics_description.RasterizerState.ConservativeRaster =
            D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;
        graphics_description.DepthStencilState.DepthEnable = FALSE;
        graphics_description.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        graphics_description.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        graphics_description.DepthStencilState.StencilEnable = FALSE;
        graphics_description.DepthStencilState.StencilReadMask = D3D12_DEFAULT_STENCIL_READ_MASK;
        graphics_description.DepthStencilState.StencilWriteMask = D3D12_DEFAULT_STENCIL_WRITE_MASK;
        graphics_description.InputLayout = {nullptr, 0};
        graphics_description.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
        graphics_description.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        graphics_description.NumRenderTargets = 1;
        graphics_description.RTVFormats[0] = view_format;
        graphics_description.DSVFormat = DXGI_FORMAT_UNKNOWN;
        graphics_description.SampleDesc.Count = 1;
        graphics_description.SampleDesc.Quality = 0;
        graphics_description.NodeMask = node_mask;
        result = device->CreateGraphicsPipelineState(
            &graphics_description,
            IID_PPV_ARGS(graphics_pipeline.GetAddressOf()));
        if (FAILED(result)) {
            return result;
        }

        graphics_description.PS = {
            g_xrfg_game_motion_synthesize_midpoint_pixel_shader,
            sizeof(g_xrfg_game_motion_synthesize_midpoint_pixel_shader)};
        result = device->CreateGraphicsPipelineState(&graphics_description,
            IID_PPV_ARGS(game_motion_graphics_pipeline.GetAddressOf()));
        if (FAILED(result)) return result;
        graphics_description.PS = {
            g_xrfg_reproject_generated_pixel_shader,
            sizeof(g_xrfg_reproject_generated_pixel_shader),
        };
        result = device->CreateGraphicsPipelineState(
            &graphics_description,
            IID_PPV_ARGS(fsr_reprojection_pipeline.GetAddressOf()));
        if (FAILED(result)) {
            return result;
        }
        graphics_description.PS = {
            g_xrfg_reproject_late_hud_pixel_shader,
            sizeof(g_xrfg_reproject_late_hud_pixel_shader),
        };
        result = device->CreateGraphicsPipelineState(
            &graphics_description,
            IID_PPV_ARGS(fsr_post_hud_pipeline.GetAddressOf()));
        if (FAILED(result)) return result;

        graphics_description.pRootSignature = fsr_cinema_root_signature.Get();
        graphics_description.VS = {
            g_xrfg_fsr_cinema_vertex_shader,
            sizeof(g_xrfg_fsr_cinema_vertex_shader),
        };
        graphics_description.PS = {
            g_xrfg_fsr_cinema_pixel_shader,
            sizeof(g_xrfg_fsr_cinema_pixel_shader),
        };
        result = device->CreateGraphicsPipelineState(
            &graphics_description,
            IID_PPV_ARGS(fsr_cinema_panel_pipeline.GetAddressOf()));
        if (FAILED(result)) return result;
        // The pullback works on display-encoded UNORM values; no raw DLSS
        // float colour or tone-map assumptions enter this pipeline.
        graphics_description.pRootSignature = fsr_cinema_root_signature.Get();
        graphics_description.VS = {g_xrfg_cinema_flatten_vertex_shader,
                                  sizeof(g_xrfg_cinema_flatten_vertex_shader)};
        graphics_description.PS = {g_xrfg_cinema_flatten_pixel_shader,
                                  sizeof(g_xrfg_cinema_flatten_pixel_shader)};
        graphics_description.RTVFormats[0] = linear_color_view_format(view_format, view_format);
        result = device->CreateGraphicsPipelineState(&graphics_description,
            IID_PPV_ARGS(cinema_flatten_pipeline.GetAddressOf()));
        if (FAILED(result)) return result;
        graphics_description.RTVFormats[0] = view_format;
        graphics_description.pRootSignature = root_signature.Get();
        graphics_description.VS = {
            g_xrfg_fullscreen_vertex_shader,
            sizeof(g_xrfg_fullscreen_vertex_shader),
        };

        // The eye-order measurement serves Hybrid, DLSS-G and FSR alike.
        auto order_description = compute_description;
        order_description.CS = {g_xrfg_eye_order_clear_shader, sizeof(g_xrfg_eye_order_clear_shader)};
        result = device->CreateComputePipelineState(&order_description,
            IID_PPV_ARGS(eye_order_clear_pipeline.GetAddressOf()));
        if (FAILED(result)) return result;
        order_description.CS = {g_xrfg_eye_order_measure_shader, sizeof(g_xrfg_eye_order_measure_shader)};
        result = device->CreateComputePipelineState(&order_description,
            IID_PPV_ARGS(eye_order_measure_pipeline.GetAddressOf()));
        if (FAILED(result)) return result;

        if (nvidia_options.hybrid) {
            if (ffx_backend) {
                auto hybrid_pack_description = compute_description;
                hybrid_pack_description.CS = {
                    g_xrfg_hybrid_pack_flow_input_shader,
                    sizeof(g_xrfg_hybrid_pack_flow_input_shader)};
                result = device->CreateComputePipelineState(&hybrid_pack_description,
                    IID_PPV_ARGS(hybrid_pack_pipeline.GetAddressOf()));
                if (FAILED(result)) return result;
            }
            auto splat_description = compute_description;
            splat_description.CS = {g_xrfg_depth_splat_clear_shader,
                sizeof(g_xrfg_depth_splat_clear_shader)};
            result = device->CreateComputePipelineState(&splat_description,
                IID_PPV_ARGS(depth_splat_clear_pipeline.GetAddressOf()));
            if (FAILED(result)) return result;
            splat_description.CS = {g_xrfg_depth_splat_build_shader,
                sizeof(g_xrfg_depth_splat_build_shader)};
            result = device->CreateComputePipelineState(&splat_description,
                IID_PPV_ARGS(depth_splat_build_pipeline.GetAddressOf()));
            if (FAILED(result)) return result;
            auto still_description = compute_description;
            still_description.CS = {g_xrfg_still_mask_build_shader,
                sizeof(g_xrfg_still_mask_build_shader)};
            result = device->CreateComputePipelineState(&still_description,
                IID_PPV_ARGS(still_mask_build_pipeline.GetAddressOf()));
            if (FAILED(result)) return result;
            still_description.CS = {g_xrfg_still_mask_dilate_shader,
                sizeof(g_xrfg_still_mask_dilate_shader)};
            result = device->CreateComputePipelineState(&still_description,
                IID_PPV_ARGS(still_mask_dilate_pipeline.GetAddressOf()));
            if (FAILED(result)) return result;
            still_description.CS = {g_xrfg_still_mask_coarse_shader,
                sizeof(g_xrfg_still_mask_coarse_shader)};
            result = device->CreateComputePipelineState(&still_description,
                IID_PPV_ARGS(still_mask_coarse_pipeline.GetAddressOf()));
            if (FAILED(result)) return result;
            still_description.CS = {g_xrfg_still_mask_global_shader,
                sizeof(g_xrfg_still_mask_global_shader)};
            result = device->CreateComputePipelineState(&still_description,
                IID_PPV_ARGS(still_mask_global_pipeline.GetAddressOf()));
            if (FAILED(result)) return result;
            if (ffx_backend) {
                graphics_description.PS = {
                    g_xrfg_hybrid_synthesize_midpoint_pixel_shader,
                    sizeof(g_xrfg_hybrid_synthesize_midpoint_pixel_shader)};
                result = device->CreateGraphicsPipelineState(&graphics_description,
                    IID_PPV_ARGS(hybrid_graphics_pipeline.GetAddressOf()));
                if (FAILED(result)) return result;
                graphics_description.PS = {
                    g_xrfg_hybrid_depth_synthesize_midpoint_pixel_shader,
                    sizeof(g_xrfg_hybrid_depth_synthesize_midpoint_pixel_shader)};
                result = device->CreateGraphicsPipelineState(&graphics_description,
                    IID_PPV_ARGS(hybrid_depth_graphics_pipeline.GetAddressOf()));
                if (FAILED(result)) return result;
                graphics_description.PS = {
                    g_xrfg_hybrid_foveated_synthesize_midpoint_pixel_shader,
                    sizeof(g_xrfg_hybrid_foveated_synthesize_midpoint_pixel_shader)};
                result = device->CreateGraphicsPipelineState(&graphics_description,
                    IID_PPV_ARGS(hybrid_foveated_graphics_pipeline.GetAddressOf()));
                if (FAILED(result)) return result;
            }
        }
        if (!nvidia_backend) {
            return S_OK;
        }
        const bool fast = nvidia_options.preset == D3D12NvidiaPerformancePreset::fast;
        if (!nvidia_options.bidirectional) {
            graphics_description.PS = {
                g_xrfg_nvidia_synthesize_midpoint_pixel_shader,
                sizeof(g_xrfg_nvidia_synthesize_midpoint_pixel_shader),
            };
            if (fast) {
                graphics_description.PS = {
                    g_xrfg_nvidia_fast_synthesize_midpoint_pixel_shader,
                    sizeof(g_xrfg_nvidia_fast_synthesize_midpoint_pixel_shader),
                };
            }
            result = device->CreateGraphicsPipelineState(
                &graphics_description,
                IID_PPV_ARGS(nvidia_graphics_pipeline.GetAddressOf()));
            if (FAILED(result)) {
                return result;
            }
        } else {
            graphics_description.PS = {
                g_xrfg_nvidia_bidirectional_synthesize_midpoint_pixel_shader,
                sizeof(g_xrfg_nvidia_bidirectional_synthesize_midpoint_pixel_shader),
            };
            if (fast) {
                graphics_description.PS = {
                    g_xrfg_nvidia_fast_bidirectional_synthesize_midpoint_pixel_shader,
                    sizeof(g_xrfg_nvidia_fast_bidirectional_synthesize_midpoint_pixel_shader),
                };
            }
            result = device->CreateGraphicsPipelineState(
                &graphics_description,
                IID_PPV_ARGS(
                    nvidia_bidirectional_graphics_pipeline.GetAddressOf()));
            if (FAILED(result)) {
                return result;
            }
        }
        if (!nvidia_options.hybrid) return S_OK;

        if (!nvidia_options.bidirectional) {
            graphics_description.PS = fast
                ? D3D12_SHADER_BYTECODE{g_xrfg_hybrid_nvidia_fast_synthesize_midpoint_pixel_shader,
                      sizeof(g_xrfg_hybrid_nvidia_fast_synthesize_midpoint_pixel_shader)}
                : D3D12_SHADER_BYTECODE{g_xrfg_hybrid_nvidia_synthesize_midpoint_pixel_shader,
                      sizeof(g_xrfg_hybrid_nvidia_synthesize_midpoint_pixel_shader)};
            result = device->CreateGraphicsPipelineState(&graphics_description,
                IID_PPV_ARGS(hybrid_nvidia_graphics_pipeline.GetAddressOf()));
            if (FAILED(result)) return result;
            graphics_description.PS = fast
                ? D3D12_SHADER_BYTECODE{g_xrfg_hybrid_nvidia_fast_depth_synthesize_midpoint_pixel_shader,
                      sizeof(g_xrfg_hybrid_nvidia_fast_depth_synthesize_midpoint_pixel_shader)}
                : D3D12_SHADER_BYTECODE{g_xrfg_hybrid_nvidia_depth_synthesize_midpoint_pixel_shader,
                      sizeof(g_xrfg_hybrid_nvidia_depth_synthesize_midpoint_pixel_shader)};
            result = device->CreateGraphicsPipelineState(&graphics_description,
                IID_PPV_ARGS(hybrid_nvidia_depth_graphics_pipeline.GetAddressOf()));
            if (FAILED(result)) return result;
            graphics_description.PS = fast
                ? D3D12_SHADER_BYTECODE{g_xrfg_hybrid_nvidia_fast_foveated_synthesize_midpoint_pixel_shader,
                      sizeof(g_xrfg_hybrid_nvidia_fast_foveated_synthesize_midpoint_pixel_shader)}
                : D3D12_SHADER_BYTECODE{g_xrfg_hybrid_nvidia_foveated_synthesize_midpoint_pixel_shader,
                      sizeof(g_xrfg_hybrid_nvidia_foveated_synthesize_midpoint_pixel_shader)};
            return device->CreateGraphicsPipelineState(&graphics_description,
                IID_PPV_ARGS(hybrid_nvidia_foveated_graphics_pipeline.GetAddressOf()));
        }
        graphics_description.PS = fast
            ? D3D12_SHADER_BYTECODE{g_xrfg_hybrid_nvidia_fast_bidirectional_synthesize_midpoint_pixel_shader,
                  sizeof(g_xrfg_hybrid_nvidia_fast_bidirectional_synthesize_midpoint_pixel_shader)}
            : D3D12_SHADER_BYTECODE{g_xrfg_hybrid_nvidia_bidirectional_synthesize_midpoint_pixel_shader,
                  sizeof(g_xrfg_hybrid_nvidia_bidirectional_synthesize_midpoint_pixel_shader)};
        result = device->CreateGraphicsPipelineState(&graphics_description,
            IID_PPV_ARGS(hybrid_nvidia_bidirectional_graphics_pipeline.GetAddressOf()));
        if (FAILED(result)) return result;
        graphics_description.PS = fast
            ? D3D12_SHADER_BYTECODE{g_xrfg_hybrid_nvidia_fast_bidirectional_depth_synthesize_midpoint_pixel_shader,
                  sizeof(g_xrfg_hybrid_nvidia_fast_bidirectional_depth_synthesize_midpoint_pixel_shader)}
            : D3D12_SHADER_BYTECODE{g_xrfg_hybrid_nvidia_bidirectional_depth_synthesize_midpoint_pixel_shader,
                  sizeof(g_xrfg_hybrid_nvidia_bidirectional_depth_synthesize_midpoint_pixel_shader)};
        result = device->CreateGraphicsPipelineState(&graphics_description,
            IID_PPV_ARGS(hybrid_nvidia_bidirectional_depth_graphics_pipeline.GetAddressOf()));
        if (FAILED(result)) return result;
        graphics_description.PS = fast
            ? D3D12_SHADER_BYTECODE{g_xrfg_hybrid_nvidia_fast_bidirectional_foveated_synthesize_midpoint_pixel_shader,
                  sizeof(g_xrfg_hybrid_nvidia_fast_bidirectional_foveated_synthesize_midpoint_pixel_shader)}
            : D3D12_SHADER_BYTECODE{g_xrfg_hybrid_nvidia_bidirectional_foveated_synthesize_midpoint_pixel_shader,
                  sizeof(g_xrfg_hybrid_nvidia_bidirectional_foveated_synthesize_midpoint_pixel_shader)};
        return device->CreateGraphicsPipelineState(&graphics_description,
            IID_PPV_ARGS(hybrid_nvidia_bidirectional_foveated_graphics_pipeline.GetAddressOf()));
    }

    [[nodiscard]] HRESULT create_fidelityfx_resources(UINT node_mask) {
        const D3D12_HEAP_PROPERTIES heap_properties =
            default_heap_properties(node_mask);

        const D3D12_RESOURCE_DESC packed_description = texture2d_description(
            packed_width,
            packed_height,
            DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        HRESULT result = device->CreateCommittedResource(
            &heap_properties,
            D3D12_HEAP_FLAG_NONE,
            &packed_description,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            nullptr,
            IID_PPV_ARGS(packed_color.GetAddressOf()));
        if (FAILED(result)) {
            return result;
        }

        const size_t scratch_size =
            ffxGetScratchMemorySizeDX12(FFX_OPTICALFLOW_CONTEXT_COUNT);
        if (scratch_size == 0) {
            return E_FAIL;
        }
        ffx_scratch.resize(scratch_size);

        FfxOpticalflowContextDescription context_description{};
        result = ffx_result(ffxGetInterfaceDX12(
            &context_description.backendInterface,
            ffxGetDeviceDX12(device.Get()),
            ffx_scratch.data(),
            ffx_scratch.size(),
            FFX_OPTICALFLOW_CONTEXT_COUNT));
        if (FAILED(result)) {
            return result;
        }
        context_description.flags = 0;
        context_description.resolution = {packed_width, packed_height};
        result = ffx_result(ffxOpticalflowContextCreate(
            &ffx_context,
            &context_description));
        if (FAILED(result)) {
            return result;
        }
        ffx_context_created = true;

        FfxOpticalflowSharedResourceDescriptions shared{};
        result = ffx_result(ffxOpticalflowGetSharedResourceDescriptions(
            &ffx_context,
            &shared));
        if (FAILED(result)) {
            return result;
        }
        flow_width = shared.opticalFlowVector.resourceDescription.width;
        flow_height = shared.opticalFlowVector.resourceDescription.height;
        if (flow_width == 0 || flow_height == 0 ||
            shared.opticalFlowVector.resourceDescription.depth != 1 ||
            shared.opticalFlowVector.resourceDescription.mipCount != 1 ||
            shared.opticalFlowSCD.resourceDescription.width != 3 ||
            shared.opticalFlowSCD.resourceDescription.height != 1) {
            return E_FAIL;
        }

        const D3D12_RESOURCE_DESC flow_description = texture2d_description(
            flow_width,
            flow_height,
            ffxGetDX12FormatFromSurfaceFormat(
                shared.opticalFlowVector.resourceDescription.format),
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        result = device->CreateCommittedResource(
            &heap_properties,
            D3D12_HEAP_FLAG_NONE,
            &flow_description,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            nullptr,
            IID_PPV_ARGS(optical_flow_vector.GetAddressOf()));
        if (FAILED(result)) {
            return result;
        }
        const D3D12_RESOURCE_DESC scene_change_description =
            texture2d_description(
                shared.opticalFlowSCD.resourceDescription.width,
                shared.opticalFlowSCD.resourceDescription.height,
                ffxGetDX12FormatFromSurfaceFormat(
                    shared.opticalFlowSCD.resourceDescription.format),
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        return device->CreateCommittedResource(
            &heap_properties,
            D3D12_HEAP_FLAG_NONE,
            &scene_change_description,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            nullptr,
            IID_PPV_ARGS(optical_flow_scene_change.GetAddressOf()));
    }

    [[nodiscard]] bool nvidia_surface_format_supported(
        NvOFHandle context,
        NV_OF_BUFFER_USAGE usage,
        DXGI_FORMAT required_format) const noexcept {
        std::uint32_t count = 0;
        if (nvidia_api.nvOFGetSurfaceFormatCountD3D12(
                context,
                usage,
                NV_OF_MODE_OPTICALFLOW,
                &count) != NV_OF_SUCCESS ||
            count == 0) {
            return false;
        }
        try {
            std::vector<DXGI_FORMAT> formats(count);
            if (nvidia_api.nvOFGetSurfaceFormatD3D12(
                    context,
                    usage,
                    NV_OF_MODE_OPTICALFLOW,
                    formats.data()) != NV_OF_SUCCESS) {
                return false;
            }
            return std::find(formats.begin(), formats.end(), required_format) !=
                   formats.end();
        } catch (...) {
            return false;
        }
    }

    [[nodiscard]] bool nvidia_capability_contains(
        NvOFHandle context,
        NV_OF_CAPS capability,
        std::uint32_t required_value) const noexcept {
        std::uint32_t count = 0;
        if (nvidia_api.nvOFGetCaps(
                context,
                capability,
                nullptr,
                &count) != NV_OF_SUCCESS ||
            count == 0) {
            return false;
        }
        try {
            std::vector<std::uint32_t> values(count);
            if (nvidia_api.nvOFGetCaps(
                    context,
                    capability,
                    values.data(),
                    &count) != NV_OF_SUCCESS) {
                return false;
            }
            return std::find(values.begin(), values.begin() + count, required_value) !=
                   values.begin() + count;
        } catch (...) {
            return false;
        }
    }

    [[nodiscard]] bool nvidia_dimension_supported(
        NvOFHandle context,
        NV_OF_CAPS minimum_capability,
        NV_OF_CAPS maximum_capability,
        std::uint32_t value) const noexcept {
        std::uint32_t minimum_count = 0;
        std::uint32_t maximum_count = 0;
        if (nvidia_api.nvOFGetCaps(
                context,
                minimum_capability,
                nullptr,
                &minimum_count) != NV_OF_SUCCESS ||
            nvidia_api.nvOFGetCaps(
                context,
                maximum_capability,
                nullptr,
                &maximum_count) != NV_OF_SUCCESS ||
            minimum_count != 1 || maximum_count != 1) {
            return false;
        }
        std::uint32_t minimum = 0;
        std::uint32_t maximum = 0;
        return nvidia_api.nvOFGetCaps(
                   context,
                   minimum_capability,
                   &minimum,
                   &minimum_count) == NV_OF_SUCCESS &&
               nvidia_api.nvOFGetCaps(
                   context,
                   maximum_capability,
                   &maximum,
                   &maximum_count) == NV_OF_SUCCESS &&
               value >= minimum && value <= maximum;
    }

    [[nodiscard]] HRESULT register_nvidia_resource(
        NvOFHandle context,
        ID3D12Resource* resource,
        NvOFGPUBufferHandle* output_handle) noexcept {
        if (resource == nullptr || output_handle == nullptr ||
            *output_handle != nullptr || fence == nullptr ||
            nvidia_fence == nullptr || next_nvidia_fence_value == 0 ||
            next_nvidia_fence_value ==
                std::numeric_limits<std::uint64_t>::max()) {
            return E_INVALIDARG;
        }
        NV_OF_REGISTER_RESOURCE_PARAMS_D3D12 parameters{};
        parameters.resource = resource;
        parameters.inputFencePoint.fence = fence.Get();
        parameters.inputFencePoint.value = 0;
        parameters.hOFGpuBuffer = output_handle;
        parameters.outputFencePoint.fence = nvidia_fence.Get();
        parameters.outputFencePoint.value = next_nvidia_fence_value;
        const HRESULT result = nvidia_result(
            nvidia_api.nvOFRegisterResourceD3D12(
                context,
                &parameters));
        if (FAILED(result)) {
            return result;
        }
        last_nvidia_fence_value = next_nvidia_fence_value;
        ++next_nvidia_fence_value;
        return S_OK;
    }

    [[nodiscard]] HRESULT create_nvidia_resources(UINT node_mask) noexcept {
        nvidia_module = LoadLibraryExW(
            // The driver installs both; a 32-bit process's System32 is SysWOW64.
#if defined(_WIN64)
            L"nvofapi64.dll",
#else
            L"nvofapi.dll",
#endif
            nullptr,
            LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (nvidia_module == nullptr) {
            return HRESULT_FROM_WIN32(GetLastError());
        }

        using CreateInstanceFunction = NV_OF_STATUS(NVOFAPI*)(
            std::uint32_t,
            NV_OF_D3D12_API_FUNCTION_LIST*);
        const auto create_instance = reinterpret_cast<CreateInstanceFunction>(
            GetProcAddress(nvidia_module, "NvOFAPICreateInstanceD3D12"));
        if (create_instance == nullptr) {
            return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
        }
        HRESULT result = nvidia_result(
            create_instance(NV_OF_API_VERSION, &nvidia_api));
        if (FAILED(result)) {
            return result;
        }
        result = device->CreateFence(
            0,
            D3D12_FENCE_FLAG_NONE,
            IID_PPV_ARGS(nvidia_fence.GetAddressOf()));
        if (FAILED(result)) {
            return result;
        }
        nvidia_eye_fences[0] = nvidia_fence;
        for (UINT eye_index = 1;
             eye_index < image_description.DepthOrArraySize &&
             eye_index < kMaxReprojectionViews;
             ++eye_index) {
            result = device->CreateFence(
                0,
                D3D12_FENCE_FLAG_NONE,
                IID_PPV_ARGS(nvidia_eye_fences[eye_index].GetAddressOf()));
            if (FAILED(result)) {
                return result;
            }
        }

        // Share one per-eye NvOFHandle across all stereo array slices when
        // possible: since disableTemporalHints is NV_OF_TRUE and the GPU has a
        // single hardware OFA engine, reusing one WxH context sequentially for
        // Eye 0 then Eye 1 halves NVOF's internal pyramid/cost/SGM VRAM with
        // zero cross-eye bleed and no stacked height-cap issues.
        nvidia_shared_context = image_description.DepthOrArraySize > 1 &&
            GetEnvironmentVariableW(L"XRFG_DISABLE_NVOF_SHARED_CONTEXT", nullptr, 0) == 0;
        nvidia_context_count = nvidia_shared_context ? 1U : image_description.DepthOrArraySize;
        if (nvidia_per_eye_packed_height != 0) {
            packed_height = nvidia_per_eye_packed_height;
        }
        packed_eye_stride = 0;

        flow_width =
            (packed_width + kNvidiaFlowBlockSize - 1U) /
            kNvidiaFlowBlockSize;
        flow_height =
            (packed_height + kNvidiaFlowBlockSize - 1U) /
            kNvidiaFlowBlockSize;
        const D3D12_HEAP_PROPERTIES heap_properties =
            default_heap_properties(node_mask);
        D3D12_RESOURCE_DESC input_description = texture2d_description(
            packed_width,
            packed_height,
            DXGI_FORMAT_B8G8R8A8_UNORM,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        D3D12_RESOURCE_DESC flow_description = texture2d_description(
            flow_width,
            flow_height,
            DXGI_FORMAT_R16G16_SINT,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
        D3D12_RESOURCE_DESC cost_description = texture2d_description(
            flow_width,
            flow_height,
            DXGI_FORMAT_R8_UINT,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);

        NV_OF_INIT_PARAMS initialization{};
        initialization.width = packed_width;
        initialization.height = packed_height;
        initialization.outGridSize = NV_OF_OUTPUT_VECTOR_GRID_SIZE_4;
        initialization.hintGridSize = NV_OF_HINT_VECTOR_GRID_SIZE_UNDEFINED;
        initialization.mode = NV_OF_MODE_OPTICALFLOW;
        switch (nvidia_options.preset) {
        case D3D12NvidiaPerformancePreset::fast:
            initialization.perfLevel = NV_OF_PERF_LEVEL_FAST;
            break;
        case D3D12NvidiaPerformancePreset::slow:
            initialization.perfLevel = NV_OF_PERF_LEVEL_SLOW;
            break;
        case D3D12NvidiaPerformancePreset::medium:
        default:
            initialization.perfLevel = NV_OF_PERF_LEVEL_MEDIUM;
            break;
        }
        initialization.enableExternalHints = NV_OF_FALSE;
        initialization.enableOutputCost = NV_OF_TRUE;
        initialization.disparityRange = NV_OF_STEREO_DISPARITY_RANGE_UNDEFINED;
        initialization.enableRoi = NV_OF_FALSE;
        initialization.predDirection = nvidia_options.bidirectional
            ? NV_OF_PRED_DIRECTION_BOTH
            : NV_OF_PRED_DIRECTION_FORWARD;
        initialization.enableGlobalFlow = NV_OF_FALSE;
        initialization.inputBufferFormat = NV_OF_BUFFER_FORMAT_ABGR8;
        for (UINT eye_index = 0;
             eye_index < nvidia_context_count;
             ++eye_index) {
            NvOFHandle& context = nvidia_contexts[eye_index];
            result = nvidia_result(nvidia_api.nvCreateOpticalFlowD3D12(
                device.Get(),
                &context));
            if (FAILED(result) || context == nullptr) {
                return FAILED(result) ? result : E_FAIL;
            }
            if (eye_index == 0) {
                nvidia_input_format = nvidia_options.grayscale_input &&
                    nvidia_surface_format_supported(context, NV_OF_BUFFER_USAGE_INPUT, DXGI_FORMAT_R8_UNORM)
                    ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
                initialization.inputBufferFormat = nvidia_input_format == DXGI_FORMAT_R8_UNORM
                    ? NV_OF_BUFFER_FORMAT_GRAYSCALE8 : NV_OF_BUFFER_FORMAT_ABGR8;
                input_description.Format = nvidia_input_format;
            }
            if (!nvidia_surface_format_supported(
                    context,
                    NV_OF_BUFFER_USAGE_INPUT,
                    nvidia_input_format) ||
                !nvidia_surface_format_supported(
                    context,
                    NV_OF_BUFFER_USAGE_OUTPUT,
                    DXGI_FORMAT_R16G16_SINT) ||
                !nvidia_surface_format_supported(
                    context,
                    NV_OF_BUFFER_USAGE_COST,
                    DXGI_FORMAT_R8_UINT) ||
                !nvidia_capability_contains(
                    context,
                    NV_OF_CAPS_SUPPORTED_OUTPUT_GRID_SIZES,
                    kNvidiaFlowBlockSize) ||
                !nvidia_dimension_supported(
                    context,
                    NV_OF_CAPS_WIDTH_MIN,
                    NV_OF_CAPS_WIDTH_MAX,
                    packed_width) ||
                !nvidia_dimension_supported(
                    context,
                    NV_OF_CAPS_HEIGHT_MIN,
                    NV_OF_CAPS_HEIGHT_MAX,
                    packed_height)) {
                return E_NOTIMPL;
            }
            result = nvidia_result(
                nvidia_api.nvOFInit(context, &initialization));
            if (FAILED(result)) {
                return result;
            }
        }

        // Each command-list work slot owns a complete OFA surface set per eye.
        // A later application frame can therefore be queued while the previous
        // slot is still executing without overwriting registered input, flow or
        // cost resources. When sharing one NvOFHandle across stereo eyes, all
        // eye surfaces register against nvidia_contexts[0] and execute in
        // fence-serialized order.
        for (UINT eye_index = 0;
             eye_index < image_description.DepthOrArraySize;
             ++eye_index) {
            NvOFHandle const context = nvidia_contexts[
                eye_index < nvidia_context_count ? eye_index : 0U];
            for (WorkSlot& slot : work_slots) {
                NvidiaEyeResources& eye = slot.nvidia_eyes[eye_index];
                const std::array<std::pair<const D3D12_RESOURCE_DESC*,
                                           ComPtr<ID3D12Resource>*>, 4>
                    resources{{
                        {&input_description, &eye.previous_input},
                        {&input_description, &eye.current_input},
                        {&flow_description, &eye.flow},
                        {&cost_description, &eye.cost},
                    }};
                for (const auto& [description, resource] : resources) {
                    result = device->CreateCommittedResource(
                        &heap_properties,
                        D3D12_HEAP_FLAG_NONE,
                        description,
                        D3D12_RESOURCE_STATE_COMMON,
                        nullptr,
                        IID_PPV_ARGS(resource->GetAddressOf()));
                    if (FAILED(result)) {
                        return result;
                    }
                }

                if (nvidia_options.bidirectional) {
                    result = device->CreateCommittedResource(
                        &heap_properties,
                        D3D12_HEAP_FLAG_NONE,
                        &flow_description,
                        D3D12_RESOURCE_STATE_COMMON,
                        nullptr,
                        IID_PPV_ARGS(eye.backward_flow.GetAddressOf()));
                    if (FAILED(result)) {
                        return result;
                    }
                    result = device->CreateCommittedResource(
                        &heap_properties,
                        D3D12_HEAP_FLAG_NONE,
                        &cost_description,
                        D3D12_RESOURCE_STATE_COMMON,
                        nullptr,
                        IID_PPV_ARGS(eye.backward_cost.GetAddressOf()));
                    if (FAILED(result)) {
                        return result;
                    }
                }

                const std::array<
                    std::pair<ID3D12Resource*, NvOFGPUBufferHandle*>, 4>
                    registrations{{
                        {eye.previous_input.Get(), &eye.previous_input_handle},
                        {eye.current_input.Get(), &eye.current_input_handle},
                        {eye.flow.Get(), &eye.flow_handle},
                        {eye.cost.Get(), &eye.cost_handle},
                    }};
                for (const auto& [resource, handle] : registrations) {
                    result = register_nvidia_resource(context, resource, handle);
                    if (FAILED(result)) {
                        return result;
                    }
                }
                if (nvidia_options.bidirectional) {
                    result = register_nvidia_resource(
                        context,
                        eye.backward_flow.Get(),
                        &eye.backward_flow_handle);
                    if (FAILED(result)) {
                        return result;
                    }
                    result = register_nvidia_resource(
                        context,
                        eye.backward_cost.Get(),
                        &eye.backward_cost_handle);
                    if (FAILED(result)) {
                        return result;
                    }
                }
            }
        }
        for (WorkSlot& slot : work_slots) {
            slot.nvidia_registration_fence_value = last_nvidia_fence_value;
        }
        return S_OK;
    }

    // A GPU timestamp as a QueryPerformanceCounter value, using the
    // calibration sampled at creation. Both clocks run at a fixed rate, so
    // one simultaneous sample plus the two frequencies is enough.
    [[nodiscard]] std::uint64_t timestamp_qpc(
        std::uint64_t gpu_ticks) const noexcept {
        if (calibration_gpu_ticks == 0 || qpc_frequency == 0 ||
            nvidia_timestamp_frequency == 0) {
            return 0;
        }
        const double gpu_delta =
            static_cast<double>(gpu_ticks) -
            static_cast<double>(calibration_gpu_ticks);
        const double qpc_delta = gpu_delta *
            static_cast<double>(qpc_frequency) /
            static_cast<double>(nvidia_timestamp_frequency);
        return static_cast<std::uint64_t>(
            static_cast<double>(calibration_qpc_ticks) + qpc_delta);
    }

    [[nodiscard]] HRESULT create_nvidia_timing_resources(
        UINT node_mask) noexcept {
        if (!nvidia_gpu_timing_enabled) {
            return S_OK;
        }
        HRESULT result = queue->GetTimestampFrequency(
            &nvidia_timestamp_frequency);
        if (FAILED(result) || nvidia_timestamp_frequency == 0) {
            return FAILED(result) ? result : E_FAIL;
        }

        D3D12_QUERY_HEAP_DESC query_description{};
        query_description.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        query_description.Count =
            kTimestampCount * static_cast<UINT>(work_slots.size());
        query_description.NodeMask = node_mask;
        LARGE_INTEGER qpc_hz{};
        if (QueryPerformanceFrequency(&qpc_hz) && qpc_hz.QuadPart > 0) {
            qpc_frequency = static_cast<std::uint64_t>(qpc_hz.QuadPart);
        }
        if (FAILED(queue->GetClockCalibration(
                &calibration_gpu_ticks, &calibration_qpc_ticks))) {
            calibration_gpu_ticks = 0;
            calibration_qpc_ticks = 0;
        }
        result = device->CreateQueryHeap(
            &query_description,
            IID_PPV_ARGS(nvidia_timestamp_heap.GetAddressOf()));
        if (FAILED(result)) {
            return result;
        }

        D3D12_HEAP_PROPERTIES readback_heap{};
        readback_heap.Type = D3D12_HEAP_TYPE_READBACK;
        readback_heap.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
        readback_heap.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
        readback_heap.CreationNodeMask = node_mask;
        readback_heap.VisibleNodeMask = node_mask;
        D3D12_RESOURCE_DESC readback_description{};
        readback_description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        readback_description.Alignment = 0;
        readback_description.Width =
            static_cast<UINT64>(query_description.Count) * sizeof(std::uint64_t);
        readback_description.Height = 1;
        readback_description.DepthOrArraySize = 1;
        readback_description.MipLevels = 1;
        readback_description.Format = DXGI_FORMAT_UNKNOWN;
        readback_description.SampleDesc.Count = 1;
        readback_description.SampleDesc.Quality = 0;
        readback_description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        readback_description.Flags = D3D12_RESOURCE_FLAG_NONE;
        return device->CreateCommittedResource(
            &readback_heap,
            D3D12_HEAP_FLAG_NONE,
            &readback_description,
            D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr,
            IID_PPV_ARGS(nvidia_timestamp_readback.GetAddressOf()));
    }

    [[nodiscard]] HRESULT create_work_slots(UINT node_mask) noexcept {

        descriptor_increment = device->GetDescriptorHandleIncrementSize(
            D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        if (descriptor_increment == 0) {
            return E_FAIL;
        }

        for (WorkSlot& slot : work_slots) {
            slot.timing_query_base = static_cast<UINT>(
                &slot - work_slots.data()) * kTimestampCount;
            if (backend == D3D12OpticalFlowBackend::nvidia)
                slot.ram_gpu.initialize(device.Get(),queue.Get(),BridgeFlightOperation::gpu_synthesis);
            HRESULT result = device->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_DIRECT,
                IID_PPV_ARGS(slot.allocator.GetAddressOf()));
            if (FAILED(result)) {
                return result;
            }
            result = device->CreateCommandList(
                node_mask,
                D3D12_COMMAND_LIST_TYPE_DIRECT,
                slot.allocator.Get(),
                nullptr,
                IID_PPV_ARGS(slot.command_list.GetAddressOf()));
            if (FAILED(result)) {
                return result;
            }
            // Stable DRED names let the host identify which bridge phase was executing when
            // a GPU device removal occurred. They have no effect on command recording/order.
            slot.command_list->SetName(L"OFXR Pack and Composite");
            result = slot.command_list->Close();
            if (FAILED(result)) {
                return result;
            }
            result = device->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_DIRECT,
                IID_PPV_ARGS(slot.current_copy_allocator.GetAddressOf()));
            if (FAILED(result)) {
                return result;
            }
            result = device->CreateCommandList(
                node_mask,
                D3D12_COMMAND_LIST_TYPE_DIRECT,
                slot.current_copy_allocator.Get(),
                nullptr,
                IID_PPV_ARGS(slot.current_copy_command_list.GetAddressOf()));
            if (FAILED(result)) {
                return result;
            }
            result = slot.current_copy_command_list->Close();
            if (FAILED(result)) {
                return result;
            }
            if(nvidia_options.rife_model>=0){
                result=device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(slot.rife_fallback_allocator.GetAddressOf()));
                if(FAILED(result))return result;
                result=device->CreateCommandList(node_mask,D3D12_COMMAND_LIST_TYPE_DIRECT,slot.rife_fallback_allocator.Get(),nullptr,IID_PPV_ARGS(slot.rife_fallback_list.GetAddressOf()));
                if(FAILED(result))return result;
                result=slot.rife_fallback_list->Close();if(FAILED(result))return result;
            }
            if (backend == D3D12OpticalFlowBackend::nvidia &&
                generation_mode == D3D12FrameGenerationMode::ofxr && !flow_resources_deferred && nvidia_options.rife_model<0) {
                result = device->CreateCommandAllocator(
                    D3D12_COMMAND_LIST_TYPE_DIRECT,
                    IID_PPV_ARGS(slot.synthesis_allocator.GetAddressOf()));
                if (FAILED(result)) {
                    return result;
                }
                result = device->CreateCommandList(
                    node_mask,
                    D3D12_COMMAND_LIST_TYPE_DIRECT,
                    slot.synthesis_allocator.Get(),
                    nullptr,
                    IID_PPV_ARGS(slot.synthesis_command_list.GetAddressOf()));
                if (FAILED(result)) {
                    return result;
                }
                slot.synthesis_command_list->SetName(L"OFXR NVIDIA Synthesis");
                result = slot.synthesis_command_list->Close();
                if (FAILED(result)) {
                    return result;
                }
                if (nvidia_gpu_timing_enabled) {
                    result = device->CreateCommandAllocator(
                        D3D12_COMMAND_LIST_TYPE_DIRECT,
                        IID_PPV_ARGS(
                            slot.timing_marker_allocator.GetAddressOf()));
                    if (FAILED(result)) {
                        return result;
                    }
                    result = device->CreateCommandList(
                        node_mask,
                        D3D12_COMMAND_LIST_TYPE_DIRECT,
                        slot.timing_marker_allocator.Get(),
                        nullptr,
                        IID_PPV_ARGS(
                            slot.timing_marker_command_list.GetAddressOf()));
                    if (FAILED(result)) {
                        return result;
                    }
                    slot.timing_marker_command_list->SetName(L"OFXR NVIDIA Timing");
                    result = slot.timing_marker_command_list->Close();
                    if (FAILED(result)) {
                        return result;
                    }
                }
            }

            D3D12_DESCRIPTOR_HEAP_DESC descriptor_description{};
            descriptor_description.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            descriptor_description.NumDescriptors = kDescriptorCount;
            descriptor_description.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            descriptor_description.NodeMask = node_mask;
            result = device->CreateDescriptorHeap(
                &descriptor_description,
                IID_PPV_ARGS(slot.descriptor_heap.GetAddressOf()));
            if (FAILED(result)) {
                return result;
            }
            const D3D12_CPU_DESCRIPTOR_HANDLE cpu_start =
                slot.descriptor_heap->GetCPUDescriptorHandleForHeapStart();

            D3D12_SHADER_RESOURCE_VIEW_DESC srv_description{};
            srv_description.Shader4ComponentMapping =
                D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv_description.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            srv_description.Texture2D.MostDetailedMip = 0;
            srv_description.Texture2D.MipLevels = 1;
            srv_description.Texture2D.PlaneSlice = 0;
            srv_description.Texture2D.ResourceMinLODClamp = 0.0F;
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav_description{};
            uav_description.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            uav_description.Texture2D.MipSlice = 0;
            uav_description.Texture2D.PlaneSlice = 0;
            if (backend == D3D12OpticalFlowBackend::nvidia) {
                for (UINT eye_index = 0;
                     eye_index < image_description.DepthOrArraySize;
                     ++eye_index) {
                    const UINT base = eye_index * kDescriptorBlockSize;
                    NvidiaEyeResources& eye = slot.nvidia_eyes[eye_index];
                    srv_description.Format = DXGI_FORMAT_R16G16_SINT;
                    device->CreateShaderResourceView(
                        eye.flow.Get(),
                        &srv_description,
                        offset_cpu_handle(
                            cpu_start,
                            base + 2,
                            descriptor_increment));
                    srv_description.Format = DXGI_FORMAT_R8_UINT;
                    device->CreateShaderResourceView(
                        eye.cost.Get(),
                        &srv_description,
                        offset_cpu_handle(
                            cpu_start,
                            base + 3,
                            descriptor_increment));
                    srv_description.Format = DXGI_FORMAT_R16G16_SINT;
                    device->CreateShaderResourceView(
                        nvidia_options.bidirectional
                            ? eye.backward_flow.Get()
                            : nullptr,
                        &srv_description,
                        offset_cpu_handle(
                            cpu_start,
                            base + 4,
                            descriptor_increment));
                    srv_description.Format = DXGI_FORMAT_R8_UINT;
                    device->CreateShaderResourceView(
                        nvidia_options.bidirectional
                            ? eye.backward_cost.Get()
                            : nullptr,
                        &srv_description,
                        offset_cpu_handle(
                            cpu_start,
                            base + 5,
                            descriptor_increment));
                    uav_description.Format = nvidia_input_format;
                    device->CreateUnorderedAccessView(
                        nullptr,
                        nullptr,
                        &uav_description,
                        offset_cpu_handle(
                            cpu_start,
                            base + kSrvDescriptorCount,
                            descriptor_increment));
                    device->CreateUnorderedAccessView(
                        eye.previous_input.Get(),
                        nullptr,
                        &uav_description,
                        offset_cpu_handle(
                            cpu_start,
                            base + kSrvDescriptorCount + 1,
                            descriptor_increment));
                    device->CreateUnorderedAccessView(
                        eye.current_input.Get(),
                        nullptr,
                        &uav_description,
                        offset_cpu_handle(
                            cpu_start,
                            base + kSrvDescriptorCount + 2,
                            descriptor_increment));
                }
            } else {
                srv_description.Format = DXGI_FORMAT_R16G16_SINT;
                device->CreateShaderResourceView(
                    optical_flow_vector.Get(),
                    &srv_description,
                    offset_cpu_handle(cpu_start, 2, descriptor_increment));
                srv_description.Format = DXGI_FORMAT_R32_UINT;
                device->CreateShaderResourceView(
                    optical_flow_scene_change.Get(),
                    &srv_description,
                    offset_cpu_handle(cpu_start, 3, descriptor_increment));
                srv_description.Format = DXGI_FORMAT_R16G16_SINT;
                device->CreateShaderResourceView(
                    optical_flow_vector.Get(),
                    &srv_description,
                    offset_cpu_handle(cpu_start, 4, descriptor_increment));
                srv_description.Format = DXGI_FORMAT_R32_UINT;
                device->CreateShaderResourceView(
                    optical_flow_scene_change.Get(),
                    &srv_description,
                    offset_cpu_handle(cpu_start, 5, descriptor_increment));
                uav_description.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                device->CreateUnorderedAccessView(
                    packed_color.Get(),
                    nullptr,
                    &uav_description,
                    offset_cpu_handle(
                        cpu_start,
                        kSrvDescriptorCount,
                        descriptor_increment));
            }
            D3D12_SHADER_RESOURCE_VIEW_DESC null_motion{};
            null_motion.Format = DXGI_FORMAT_R16G16_FLOAT;
            null_motion.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            null_motion.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            null_motion.Texture2DArray.MostDetailedMip = 0;
            null_motion.Texture2DArray.MipLevels = 1;
            null_motion.Texture2DArray.FirstArraySlice = 0;
            null_motion.Texture2DArray.ArraySize = 1;
            const UINT block_count = backend == D3D12OpticalFlowBackend::nvidia
                ? image_description.DepthOrArraySize
                : 1U;
            for (UINT block = 0; block < block_count; ++block) {
                device->CreateShaderResourceView(nullptr, &null_motion,
                    offset_cpu_handle(cpu_start,
                        block * kDescriptorBlockSize + 6U,
                        descriptor_increment));
            }
            // Every block's t8/t9/t10 and the splat's and still mask's UAV
            // tables: null until a Hybrid pair with the depth search or the
            // HUD fix binds them.
            D3D12_SHADER_RESOURCE_VIEW_DESC null_array = null_motion;
            for (UINT block = 0; block < kMaxReprojectionViews; ++block) {
                null_array.Format = DXGI_FORMAT_R32_FLOAT;
                device->CreateShaderResourceView(nullptr, &null_array,
                    offset_cpu_handle(cpu_start, block * kDescriptorBlockSize + 8U, descriptor_increment));
                null_array.Format = DXGI_FORMAT_R32_UINT;
                device->CreateShaderResourceView(nullptr, &null_array,
                    offset_cpu_handle(cpu_start, block * kDescriptorBlockSize + 9U, descriptor_increment));
                null_array.Format = DXGI_FORMAT_R8_UINT;
                device->CreateShaderResourceView(nullptr, &null_array,
                    offset_cpu_handle(cpu_start, block * kDescriptorBlockSize + 10U, descriptor_increment));
                D3D12_SHADER_RESOURCE_VIEW_DESC null_region{};
                null_region.Format = DXGI_FORMAT_R32_TYPELESS;
                null_region.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                null_region.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                null_region.Buffer.NumElements = kDepthRegionFloatsPerEye;
                null_region.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                device->CreateShaderResourceView(nullptr, &null_region,
                    offset_cpu_handle(cpu_start, block * kDescriptorBlockSize + 11U, descriptor_increment));
                null_array.Format = DXGI_FORMAT_R16G16_FLOAT;
                device->CreateShaderResourceView(nullptr, &null_array,
                    offset_cpu_handle(cpu_start, block * kDescriptorBlockSize + 12U, descriptor_increment));
                null_array.Format = DXGI_FORMAT_R32_FLOAT;
                device->CreateShaderResourceView(nullptr, &null_array,
                    offset_cpu_handle(cpu_start, block * kDescriptorBlockSize + 13U, descriptor_increment));
                null_array.Format = DXGI_FORMAT_R8_UINT;
                device->CreateShaderResourceView(nullptr, &null_array,
                    offset_cpu_handle(cpu_start, block * kDescriptorBlockSize + 14U, descriptor_increment));
            }
            D3D12_UNORDERED_ACCESS_VIEW_DESC null_splat{};
            null_splat.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
            null_splat.Texture2DArray.ArraySize = 1;
            for (UINT index = 0; index < kMaxReprojectionViews * kUavDescriptorCount; ++index) {
                null_splat.Format = (index % kUavDescriptorCount) == 1U
                    ? DXGI_FORMAT_R8_UINT : DXGI_FORMAT_R32_UINT;
                device->CreateUnorderedAccessView(nullptr, nullptr, &null_splat,
                    offset_cpu_handle(cpu_start, kSplatDescriptorBase + index, descriptor_increment));
            }
            null_splat.Format = DXGI_FORMAT_R8_UINT;
            for (UINT index = 0; index < kUavDescriptorCount; ++index)
                device->CreateUnorderedAccessView(nullptr, nullptr, &null_splat,
                    offset_cpu_handle(cpu_start, kStillMaskDescriptorBase + index, descriptor_increment));
        }
        return S_OK;
    }

    [[nodiscard]] HRESULT create_rtv_heap(UINT node_mask) noexcept {
        // Synthetic destinations first, then current: the current ones exist
        // only so the diagnostic marker can be drawn on the real frame, which
        // is otherwise indistinguishable from a frame that never arrived.
        const UINT64 descriptor_count =
            static_cast<UINT64>(synthetic_destinations.size() +
                current_destinations.size()) *
            image_description.DepthOrArraySize;
        if (descriptor_count == 0 ||
            descriptor_count > std::numeric_limits<UINT>::max()) {
            return E_INVALIDARG;
        }

        D3D12_DESCRIPTOR_HEAP_DESC description{};
        description.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        description.NumDescriptors = static_cast<UINT>(descriptor_count);
        description.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        description.NodeMask = node_mask;
        HRESULT result = device->CreateDescriptorHeap(
            &description,
            IID_PPV_ARGS(rtv_heap.GetAddressOf()));
        if (FAILED(result)) {
            return result;
        }
        rtv_increment = device->GetDescriptorHandleIncrementSize(
            D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        if (rtv_increment == 0) {
            return E_FAIL;
        }

        D3D12_RENDER_TARGET_VIEW_DESC rtv_description{};
        rtv_description.Format = view_format;
        rtv_description.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
        rtv_description.Texture2DArray.MipSlice = 0;
        rtv_description.Texture2DArray.ArraySize = 1;
        rtv_description.Texture2DArray.PlaneSlice = 0;
        const D3D12_CPU_DESCRIPTOR_HANDLE start =
            rtv_heap->GetCPUDescriptorHandleForHeapStart();
        UINT descriptor_index = 0;
        for (const Destination& destination : synthetic_destinations) {
            for (UINT slice = 0; slice < image_description.DepthOrArraySize;
                 ++slice) {
                rtv_description.Texture2DArray.FirstArraySlice = slice;
                device->CreateRenderTargetView(
                    destination.resource.Get(),
                    &rtv_description,
                    offset_cpu_handle(start, descriptor_index, rtv_increment));
                ++descriptor_index;
            }
        }
        current_rtv_base = descriptor_index;
        for (const Destination& destination : current_destinations) {
            for (UINT slice = 0; slice < image_description.DepthOrArraySize;
                 ++slice) {
                rtv_description.Texture2DArray.FirstArraySlice = slice;
                device->CreateRenderTargetView(
                    destination.resource.Get(),
                    &rtv_description,
                    offset_cpu_handle(start, descriptor_index, rtv_increment));
                ++descriptor_index;
            }
        }
        return S_OK;
    }

    [[nodiscard]] HRESULT initialize(
        ID3D12Device* input_device,
        ID3D12CommandQueue* input_queue,
        std::shared_ptr<D3D12SwapchainHistory> input_history,
        std::span<ID3D12Resource* const> input_current_images,
        std::span<ID3D12Resource* const> input_synthetic_images,
        DXGI_FORMAT input_view_format,
        D3D12_RESOURCE_STATES input_release_state,
        D3D12OpticalFlowBackend input_backend,
        D3D12NvidiaOpticalFlowOptions input_nvidia_options,
        bool enable_nvidia_gpu_timing,
        D3D12FrameGenerationMode input_generation_mode,
        bool input_allow_luke_guide_device_alias,
        bool defer_flow_resources = false,
        bool isolate_submission_queue = false) {
        // Initialization-only F9 diagnostics. Preserve every validation rule;
        // the public HRESULT alone cannot identify a failed transport contract.
        const auto invalid_argument=[&](std::uint32_t stage,std::size_t index=0,
            ID3D12Resource* resource=nullptr) -> HRESULT {
            auto& log=bridge_flight_logger();
            if(log.enabled()) {
                constexpr std::uint64_t tag=0x661D0000ULL;
                const auto emit=[&](std::uint32_t part,std::uint64_t b,std::uint64_t c) {
                    log.event(BridgeFlightOperation::synthesis_initialize,E_INVALIDARG,tag|part,b,c);
                };
                emit(stage,index,reinterpret_cast<std::uintptr_t>(resource));
                emit(100,reinterpret_cast<std::uintptr_t>(input_device),reinterpret_cast<std::uintptr_t>(input_queue));
                emit(101,(std::uint64_t(input_current_images.size())<<32)|input_synthetic_images.size(),
                    (std::uint64_t(input_release_state)<<32)|static_cast<std::uint32_t>(input_view_format));
                emit(102,static_cast<std::uint64_t>(input_backend),static_cast<std::uint64_t>(input_generation_mode));
                std::uint64_t bad=(!input_device?1ULL:0)|(!input_queue?2ULL:0)|(!input_history?4ULL:0)|
                    (input_history&&!input_history->initialized()?8ULL:0)|
                    (input_current_images.empty()?16ULL:0)|(input_synthetic_images.empty()?32ULL:0)|
                    ((input_release_state!=D3D12_RESOURCE_STATE_RENDER_TARGET && input_release_state!=D3D12_RESOURCE_STATE_COMMON)?64ULL:0);
                if(input_queue) {
                    const auto q=input_queue->GetDesc();
                    if(q.Type!=D3D12_COMMAND_LIST_TYPE_DIRECT)bad|=128;
                    if(!same_device(input_device,input_queue))bad|=256;
                    ComPtr<ID3D12Device> owner;
                    const auto hr=input_queue->GetDevice(IID_PPV_ARGS(owner.GetAddressOf()));
                    emit(103,reinterpret_cast<std::uintptr_t>(owner.Get()),static_cast<std::uint32_t>(hr));
                    emit(104,(std::uint64_t(q.Type)<<32)|q.NodeMask,static_cast<std::uint32_t>(q.Priority));
                }
                emit(105,bad,(std::uint64_t(defer_flow_resources)<<1)|input_allow_luke_guide_device_alias);
                if(resource) {
                    const auto desc=resource->GetDesc();
                    emit(110,(std::uint64_t(desc.Width)<<32)|desc.Height,
                        (std::uint64_t(desc.Format)<<32)|desc.DepthOrArraySize);
                    emit(111,(std::uint64_t(desc.Flags)<<32)|desc.MipLevels,
                        (std::uint64_t(desc.SampleDesc.Count)<<32)|desc.SampleDesc.Quality);
                    emit(112,static_cast<std::uint64_t>(desc.Dimension),static_cast<std::uint64_t>(desc.Layout));
                    ComPtr<ID3D12Device> owner;
                    const auto hr=resource->GetDevice(IID_PPV_ARGS(owner.GetAddressOf()));
                    emit(113,reinterpret_cast<std::uintptr_t>(owner.Get()),static_cast<std::uint32_t>(hr));
                }
            }
            return E_INVALIDARG;
        };
        if (input_device == nullptr || input_queue == nullptr ||
            input_history == nullptr || !input_history->initialized() ||
            input_synthetic_images.empty() ||
            (input_release_state != D3D12_RESOURCE_STATE_RENDER_TARGET &&
             input_release_state != D3D12_RESOURCE_STATE_COMMON) ||
            input_queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT ||
            !same_device(input_device, input_queue) ||
            (input_backend != D3D12OpticalFlowBackend::fidelity_fx &&
             input_backend != D3D12OpticalFlowBackend::nvidia) ||
            (input_generation_mode != D3D12FrameGenerationMode::ofxr &&
             input_generation_mode != D3D12FrameGenerationMode::fsr3 &&
             input_generation_mode != D3D12FrameGenerationMode::native_dlss)) {
            return invalid_argument(1);
        }

        ID3D12Resource* const first = input_current_images.empty()
            ? input_synthetic_images.front()
            : input_current_images.front();
        if (first == nullptr || !same_adapter(input_device, first)) {
            return invalid_argument(2,0,first);
        }
        const D3D12_RESOURCE_DESC description = first->GetDesc();
        if (description.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            description.Width == 0 ||
            description.Width > static_cast<UINT64>(std::numeric_limits<LONG>::max()) ||
            description.Height == 0 ||
            description.Height > static_cast<UINT>(std::numeric_limits<LONG>::max()) ||
            description.DepthOrArraySize == 0 ||
            description.DepthOrArraySize > kMaxReprojectionViews ||
            description.MipLevels != 1 ||
            description.SampleDesc.Count != 1 ||
            description.SampleDesc.Quality != 0 ||
            (description.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) == 0 ||
            !compatible_view_format(description.Format, input_view_format)) {
            return invalid_argument(3,0,first);
        }

        D3D12_FEATURE_DATA_FORMAT_SUPPORT format_support{};
        format_support.Format = input_view_format;
        HRESULT result = input_device->CheckFeatureSupport(
            D3D12_FEATURE_FORMAT_SUPPORT,
            &format_support,
            sizeof(format_support));
        constexpr D3D12_FORMAT_SUPPORT1 kRequiredSupport =
            D3D12_FORMAT_SUPPORT1_TEXTURE2D |
            D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE |
            D3D12_FORMAT_SUPPORT1_RENDER_TARGET;
        if (FAILED(result) ||
            (format_support.Support1 & kRequiredSupport) != kRequiredSupport) {
            return FAILED(result) ? result : E_NOTIMPL;
        }

        D3D12_FEATURE_DATA_FORMAT_SUPPORT packed_format_support{};
        packed_format_support.Format =
            input_backend == D3D12OpticalFlowBackend::nvidia
                ? DXGI_FORMAT_B8G8R8A8_UNORM
                : DXGI_FORMAT_R8G8B8A8_UNORM;
        result = input_device->CheckFeatureSupport(
            D3D12_FEATURE_FORMAT_SUPPORT,
            &packed_format_support,
            sizeof(packed_format_support));
        if (FAILED(result) ||
            (packed_format_support.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D) == 0 ||
            (packed_format_support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) == 0) {
            return FAILED(result) ? result : E_NOTIMPL;
        }

        const auto contains_resource = [](
            const std::vector<Destination>& retained,
            ID3D12Resource* resource) noexcept {
            return std::any_of(
                retained.begin(),
                retained.end(),
                [resource](const Destination& destination) noexcept {
                    return destination.resource.Get() == resource;
                });
        };

        current_destinations.reserve(input_current_images.size());
        for (ID3D12Resource* image : input_current_images) {
            if (image == nullptr || !same_adapter(input_device, image) ||
                !copy_compatible(description, image->GetDesc()) ||
                (image->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) == 0 ||
                !compatible_view_format(image->GetDesc().Format, input_view_format) ||
                contains_resource(current_destinations, image)) {
                return invalid_argument(4,current_destinations.size(),image);
            }
            Destination destination{};
            destination.resource = image;
            current_destinations.push_back(std::move(destination));
        }

        synthetic_destinations.reserve(input_synthetic_images.size());
        for (ID3D12Resource* image : input_synthetic_images) {
            if (image == nullptr || !same_adapter(input_device, image) ||
                !copy_compatible(description, image->GetDesc()) ||
                !compatible_view_format(image->GetDesc().Format, input_view_format) ||
                (image->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) == 0 ||
                contains_resource(current_destinations, image) ||
                contains_resource(synthetic_destinations, image)) {
                return invalid_argument(5,synthetic_destinations.size(),image);
            }
            Destination destination{};
            destination.resource = image;
            synthetic_destinations.push_back(std::move(destination));
        }

        const UINT width = static_cast<UINT>(description.Width);
        flow_block_size =
            input_backend == D3D12OpticalFlowBackend::nvidia
                ? kNvidiaFlowBlockSize
                : kFidelityFxFlowBlockSize;
        const bool separate_nvidia_eyes =
            input_backend == D3D12OpticalFlowBackend::nvidia;
        // One input scale for whichever backend is running. The FidelityFX
        // path packs both eyes into one texture, so its stride and packed
        // height come from the scaled per-eye height, not the source.
        const NvidiaInputScaleRatio scale =
            input_nvidia_options.rife_model>=0 && input_nvidia_options.rife_resolution_percent>0
                ? NvidiaInputScaleRatio{static_cast<UINT>(std::clamp(input_nvidia_options.rife_resolution_percent,10,40)),100U}
                : nvidia_input_scale_ratio(input_nvidia_options.input_scale);
        const auto scaled = [&](UINT64 value) -> UINT64 {
            return (value * scale.numerator + scale.denominator - 1U) /
                scale.denominator;
        };
        const UINT64 flow_input_width = scaled(width);
        const UINT64 flow_input_height =
            scaled(description.Height);
        const UINT64 stride = separate_nvidia_eyes
            ? 0U
            : (flow_input_height + kEyeGapPixels +
               flow_block_size - 1U) /
                  flow_block_size * flow_block_size;
        const UINT64 unaligned_packed_height = separate_nvidia_eyes
            ? flow_input_height
            : stride * (description.DepthOrArraySize - 1U) +
                  flow_input_height;
        const UINT64 packed_height_value = std::max<UINT64>(
            (unaligned_packed_height + flow_block_size - 1U) /
                flow_block_size * flow_block_size,
            kMinimumFlowDimension);
        const UINT64 packed_width_value = std::max<UINT64>(
            (flow_input_width + flow_block_size - 1U) /
                flow_block_size * flow_block_size,
            kMinimumFlowDimension);
        if ((!separate_nvidia_eyes &&
             description.Height >
                 D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION - kEyeGapPixels) ||
            stride > std::numeric_limits<UINT>::max() ||
            unaligned_packed_height > std::numeric_limits<UINT>::max() ||
            packed_width_value > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION ||
            packed_height_value > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION) {
            return invalid_argument(6,0,first);
        }
        packed_width = static_cast<UINT>(packed_width_value);
        packed_height = static_cast<UINT>(packed_height_value);
        packed_eye_stride = static_cast<UINT>(stride);
        nvidia_per_eye_packed_height = separate_nvidia_eyes ? packed_height : 0U;

        device = input_device;
        this->input_queue = input_queue;
        isolated_submission_queue = isolate_submission_queue;
        queue = input_queue;
        if (isolated_submission_queue ||
            (input_nvidia_options.rife_model >= 0 && input_nvidia_options.rife_async && !defer_flow_resources)) {
            // A session queue serializes pack/copy for sibling projection
            // resources behind each other's OFA or producer-fence waits.
            // Independent owns exact input/output receipts: give each engine
            // its own order, preserving every producer/consumer dependency.
            // RIFE also requires this to avoid future-acquire cycles.
            const auto queue_description = input_queue->GetDesc();
            queue.Reset();
            result = device->CreateCommandQueue(&queue_description, IID_PPV_ARGS(&queue));
            if (FAILED(result)) return result;
            queue->SetName(isolated_submission_queue ? L"OFXR independent projection synthesis" : L"OFXR asynchronous RIFE eye");
        }
        history = std::move(input_history);
        image_description = description;
        view_format = input_view_format;
        release_state = input_release_state;
        backend = input_backend;
        nvidia_options = input_nvidia_options;
        generation_mode = input_generation_mode;
        // Timing is no longer NVIDIA only: the span marks below are written by
        // both backends, and FidelityFX is the one that had no measurement.
        allow_luke_guide_device_alias =
            input_allow_luke_guide_device_alias;
        flow_resources_deferred = defer_flow_resources && input_generation_mode == D3D12FrameGenerationMode::ofxr;
        requested_gpu_timing = enable_nvidia_gpu_timing;
        nvidia_gpu_timing_enabled = enable_nvidia_gpu_timing && !flow_resources_deferred;
        const UINT node_mask = queue->GetDesc().NodeMask;

        result = create_root_signature_and_pipelines(node_mask);
        if (FAILED(result)) {
            return result;
        }
        result = device->CreateFence(
            0,
            D3D12_FENCE_FLAG_NONE,
            IID_PPV_ARGS(fence.GetAddressOf()));
        if (FAILED(result)) {
            return result;
        }
        result = device->CreateFence(
            0,
            D3D12_FENCE_FLAG_NONE,
            IID_PPV_ARGS(drain_fence.GetAddressOf()));
        if (FAILED(result)) {
            return result;
        }
        fence_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (fence_event == nullptr) {
            const DWORD error = GetLastError();
            return HRESULT_FROM_WIN32(
                error == ERROR_SUCCESS ? ERROR_NOT_ENOUGH_MEMORY : error);
        }
        // FSR owns its optical-flow contexts. Its dispatch returns before the
        // ordinary OFXR optical backend, just as native DLSS-G does. Selecting
        // it must not allocate an unused second flow engine per swapchain.
        result = input_nvidia_options.rife_model>=0 || flow_resources_deferred || generation_mode != D3D12FrameGenerationMode::ofxr ? S_OK
                 : backend == D3D12OpticalFlowBackend::nvidia
                     ? create_nvidia_resources(node_mask)
                     : create_fidelityfx_resources(node_mask);
        if (FAILED(result)) {
            return result;
        }
        result = create_nvidia_timing_resources(node_mask);
        if (FAILED(result)) {
            nvidia_gpu_timing_enabled = false;
            nvidia_timestamp_frequency = 0;
            nvidia_timestamp_readback.Reset();
            nvidia_timestamp_heap.Reset();
        }
        result = create_work_slots(node_mask);
        if (FAILED(result)) {
            return result;
        }
        result = create_rtv_heap(node_mask);
        if (FAILED(result)) {
            return result;
        }
        if (generation_mode == D3D12FrameGenerationMode::native_dlss) {
            native_dlss = std::make_unique<D3D12NativeDlssG>();
            result = native_dlss->initialize(device.Get(), queue.Get(), image_description, view_format,
                nvidia_options.native_scale,allow_luke_guide_device_alias && nvidia_options.ofr);
            if (FAILED(result)) return result;
            native_dlss->set_retain_outputs(nvidia_options.retain_native_outputs);
        }
        if (generation_mode == D3D12FrameGenerationMode::fsr3) {
            for (auto& generator : fsr_frame_generators) {
                generator = std::make_unique<D3D12FsrFrameGenerator>();
                result = generator->initialize(
                    device.Get(), image_description, view_format);
                if (FAILED(result)) return result;
            }
        }
        if(nvidia_options.rife_model>=0 && !flow_resources_deferred){
            if(generation_mode!=D3D12FrameGenerationMode::ofxr)return E_INVALIDARG;
            rife=std::make_unique<D3D12Rife>();
            constexpr float scales[]{1.F,.75F,.5F,.25F,.20F,1.F/6.F,1.F/3.F};
            result=rife->initialize(device.Get(),queue.Get(),view_format,nvidia_options.rife_model,
                nvidia_options.rife_resolution_percent>0
                    ? float(std::clamp(nvidia_options.rife_resolution_percent,10,40))/100.F
                    : scales[std::clamp(static_cast<int>(nvidia_options.input_scale),0,6)],nvidia_options.rife_legacy);
            if(FAILED(result))return result;
        }
        if(rife && nvidia_options.rife_async)rife_thread=std::thread([this]{run_rife_work();});
        synthesis_enabled = true;
        return S_OK;
    }

    [[nodiscard]] static HRESULT fence_status(
        ID3D12Fence* input_fence,
        std::uint64_t value) noexcept {
        if (value == 0) {
            return S_OK;
        }
        if (input_fence == nullptr) {
            return E_UNEXPECTED;
        }
        const std::uint64_t completed = input_fence->GetCompletedValue();
        if (completed == std::numeric_limits<std::uint64_t>::max()) {
            return E_FAIL;
        }
        return completed >= value ? S_OK : S_FALSE;
    }

    [[nodiscard]] std::uint64_t timestamp_microseconds(
        std::uint64_t begin,
        std::uint64_t end) const noexcept {
        if (end < begin || nvidia_timestamp_frequency == 0) {
            return 0;
        }
        const long double microseconds =
            static_cast<long double>(end - begin) * 1'000'000.0L /
            static_cast<long double>(nvidia_timestamp_frequency);
        return microseconds >=
                static_cast<long double>(
                    std::numeric_limits<std::uint64_t>::max())
            ? std::numeric_limits<std::uint64_t>::max()
            : static_cast<std::uint64_t>(microseconds + 0.5L);
    }

    [[nodiscard]] HRESULT harvest_nvidia_gpu_timing(
        WorkSlot& slot) noexcept {
        if (!nvidia_gpu_timing_enabled || !slot.timing_pending) {
            return S_FALSE;
        }
        const HRESULT status = fence_status(fence.Get(), slot.fence_value);
        if (status != S_OK) {
            return status;
        }

        if(rife && slot.rife_result && slot.rife_result->resolve()==0){
            slot.timing_pending=false;return S_FALSE; // fallback is not a completed inference span
        }
        const SIZE_T byte_begin =
            static_cast<SIZE_T>(slot.timing_query_base) *
            sizeof(std::uint64_t);
        const SIZE_T byte_end = byte_begin +
            kTimestampCount * sizeof(std::uint64_t);
        const D3D12_RANGE read_range{byte_begin, byte_end};
        void* mapped = nullptr;
        HRESULT result = nvidia_timestamp_readback->Map(
            0, &read_range, &mapped);
        if (FAILED(result) || mapped == nullptr) {
            slot.timing_pending = false;
            return FAILED(result) ? result : E_FAIL;
        }
        const auto* timestamps = static_cast<const std::uint64_t*>(mapped) +
            slot.timing_query_base;
        std::array<std::uint64_t, kTimestampCount> values{};
        std::copy_n(timestamps, values.size(), values.begin());
        const D3D12_RANGE no_write{0, 0};
        nvidia_timestamp_readback->Unmap(0, &no_write);

        // The span marks are written by both backends; the stage marks only
        // by NVIDIA, so their ordering is checked only where they exist.
        slot.cached_timing = slot.timing_metadata;
        slot.cached_timing.gpu_begin_qpc = timestamp_qpc(values[kSpanBegin]);
        slot.cached_timing.gpu_end_qpc = timestamp_qpc(values[kSpanEnd]);
        slot.cached_timing.total_microseconds = timestamp_microseconds(
            values[kSpanBegin], values[kSpanEnd]);
        if (backend != D3D12OpticalFlowBackend::nvidia && !rife) {
            slot.timing_pending = false;
            slot.timing_cached = true;
            return S_OK;
        }
        if (values[kNvidiaTimestampPackBegin] >
                values[kNvidiaTimestampPackEnd] ||
            values[kNvidiaTimestampPackEnd] >
                values[kNvidiaTimestampEye0End] ||
            values[kNvidiaTimestampEye0End] >
                values[kNvidiaTimestampCompositionBegin] ||
            values[kNvidiaTimestampCompositionBegin] >
                values[kNvidiaTimestampCompositionEnd]) {
            slot.timing_pending = false;
            return E_FAIL;
        }

        slot.cached_timing.pack_microseconds = timestamp_microseconds(
            values[kNvidiaTimestampPackBegin],
            values[kNvidiaTimestampPackEnd]);
        slot.cached_timing.eye0_microseconds = timestamp_microseconds(
            values[kNvidiaTimestampPackEnd],
            values[kNvidiaTimestampEye0End]);
        slot.cached_timing.eye1_microseconds =
            slot.cached_timing.eye_count > 1
                ? timestamp_microseconds(
                      values[kNvidiaTimestampEye0End],
                      values[kNvidiaTimestampCompositionBegin])
                : 0;
        slot.cached_timing.composition_microseconds = timestamp_microseconds(
            values[kNvidiaTimestampCompositionBegin],
            values[kNvidiaTimestampCompositionEnd]);
        slot.cached_timing.total_microseconds = timestamp_microseconds(
            values[kNvidiaTimestampPackBegin],
            values[kNvidiaTimestampCompositionEnd]);
        slot.timing_pending = false;
        slot.timing_cached = true;
        return S_OK;
    }

    [[nodiscard]] HRESULT consume_nvidia_gpu_timing(
        D3D12NvidiaGpuTiming* output_timing) noexcept {
        if (output_timing == nullptr) {
            return E_POINTER;
        }
        *output_timing = {};
        if (!nvidia_gpu_timing_enabled) {
            return S_FALSE;
        }
        for (std::uint32_t offset = 0; offset < work_slots.size(); ++offset) {
            const std::uint32_t index =
                (next_timing_slot + offset) %
                static_cast<std::uint32_t>(work_slots.size());
            WorkSlot& slot = work_slots[index];
            if (!slot.timing_cached) {
                const HRESULT result = harvest_nvidia_gpu_timing(slot);
                if (FAILED(result)) {
                    return result;
                }
            }
            if (slot.timing_cached) {
                *output_timing = slot.cached_timing;
                slot.cached_timing = {};
                slot.timing_cached = false;
                next_timing_slot = (index + 1U) %
                    static_cast<std::uint32_t>(work_slots.size());
                return S_OK;
            }
        }
        return S_FALSE;
    }

    [[nodiscard]] HRESULT wait_for_fence(
        ID3D12Fence* input_fence,
        std::uint64_t value) noexcept {
        if (fence_event == nullptr) {
            return E_UNEXPECTED;
        }
        for (;;) {
            const HRESULT status = fence_status(input_fence, value);
            if (status != S_FALSE) {
                return status;
            }
            HRESULT result = input_fence->SetEventOnCompletion(value, fence_event);
            if (FAILED(result)) {
                return result;
            }
            if (WaitForSingleObject(fence_event, INFINITE) != WAIT_OBJECT_0) {
                const DWORD error = GetLastError();
                return HRESULT_FROM_WIN32(
                    error == ERROR_SUCCESS ? ERROR_GEN_FAILURE : error);
            }
            // A prior bounded wait may still own a registration on this
            // reusable event. Its earlier fence can therefore wake us before
            // the target above; validate and re-arm instead of reporting a
            // false synchronization failure.
        }
    }

    [[nodiscard]] HRESULT submission_available() noexcept {
        if (last_submitted_fence_value == 0) {
            return S_OK;
        }
        const HRESULT status =
            fence_status(fence.Get(), last_submitted_fence_value);
        if (status == S_FALSE) {
            return HRESULT_FROM_WIN32(ERROR_BUSY);
        }
        if (FAILED(status)) {
            synthesis_enabled = false;
        }
        return status;
    }


    [[nodiscard]] HRESULT wait_for_previous_submission(
        std::uint32_t timeout_milliseconds) noexcept {
        if (last_submitted_fence_value == 0) {
            return S_OK;
        }

        // last_submitted_fence_value is the value a deferred copy will signal,
        // so waiting for it without submitting that copy can only time out.
        static_cast<void>(flush_pending_copy());

        const HRESULT initial_status =
            fence_status(fence.Get(), last_submitted_fence_value);
        if (initial_status == S_OK) {
            return S_OK;
        }
        if (FAILED(initial_status)) {
            synthesis_enabled = false;
            return initial_status;
        }
        if (fence_event == nullptr) {
            synthesis_enabled = false;
            return E_UNEXPECTED;
        }

        auto& flight = bridge_flight_logger();
        const auto token = flight.begin(
            BridgeFlightOperation::synthesis_frame_start_wait,
            reinterpret_cast<std::uintptr_t>(fence.Get()),
            last_submitted_fence_value,
            fence->GetCompletedValue());

        HRESULT result = S_FALSE;
        const ULONGLONG deadline =
            GetTickCount64() + timeout_milliseconds;
        while (result == S_FALSE) {
            result = fence_status(fence.Get(), last_submitted_fence_value);
            if (result != S_FALSE) {
                break;
            }
            result = fence->SetEventOnCompletion(
                last_submitted_fence_value,
                fence_event);
            if (FAILED(result)) {
                break;
            }
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) {
                result = HRESULT_FROM_WIN32(ERROR_BUSY);
                break;
            }
            const DWORD remaining = static_cast<DWORD>(deadline - now);
            const DWORD wait_result = WaitForSingleObject(fence_event, remaining);
            if (wait_result == WAIT_TIMEOUT) {
                result = HRESULT_FROM_WIN32(ERROR_BUSY);
            } else if (wait_result != WAIT_OBJECT_0) {
                const DWORD error = GetLastError();
                result = HRESULT_FROM_WIN32(
                    error == ERROR_SUCCESS ? ERROR_GEN_FAILURE : error);
            } else {
                // May be a stale registration left by an earlier bounded
                // wait. The loop checks the actual fence and re-arms while
                // preserving the original deadline.
                result = S_FALSE;
                if (GetTickCount64() >= deadline) {
                    result = HRESULT_FROM_WIN32(ERROR_BUSY);
                }
            }
        }

        flight.end(
            token,
            BridgeFlightOperation::synthesis_frame_start_wait,
            result,
            reinterpret_cast<std::uintptr_t>(fence.Get()),
            last_submitted_fence_value,
            fence->GetCompletedValue());
        if (FAILED(result) &&
            result != HRESULT_FROM_WIN32(ERROR_BUSY)) {
            synthesis_enabled = false;
        }
        return result;
    }

    [[nodiscard]] HRESULT destination_available(
        const Destination& destination) noexcept {
        const HRESULT status = fence_status(fence.Get(), destination.fence_value);
        if (status == S_FALSE) {
            return HRESULT_FROM_WIN32(ERROR_BUSY);
        }
        if (FAILED(status)) {
            synthesis_enabled = false;
        }
        return status;
    }

    [[nodiscard]] HRESULT acquire_work_slot(std::uint32_t* output_index) noexcept {
        if (output_index == nullptr) {
            return E_POINTER;
        }
        for (std::uint32_t offset = 0; offset < work_slots.size(); ++offset) {
            const std::uint32_t index =
                (next_work_slot + offset) %
                static_cast<std::uint32_t>(work_slots.size());
            const HRESULT status =
                fence_status(fence.Get(), work_slots[index].fence_value);
            if (status == S_OK) {
                const HRESULT timing_result =
                    harvest_nvidia_gpu_timing(work_slots[index]);
                if (FAILED(timing_result)) {
                    work_slots[index].timing_pending = false;
                }
                *output_index = index;
                return S_OK;
            }
            if (FAILED(status)) {
                synthesis_enabled = false;
                return status;
            }
        }
        return HRESULT_FROM_WIN32(ERROR_BUSY);
    }

    [[nodiscard]] HRESULT acquire_source(
        const D3D12HistoryCaptureTicket& ticket,
        std::span<const D3D12ReprojectionView> source_views,
        RollingSource* output_source) noexcept {
        if (output_source == nullptr) {
            return E_POINTER;
        }
        output_source->clear();
        if (!valid_view_layout(
                source_views,
                static_cast<UINT>(image_description.Width),
                image_description.Height,
                image_description.DepthOrArraySize)) {
            return E_INVALIDARG;
        }
        ID3D12Resource* raw_resource = nullptr;
        ID3D12Fence* raw_fence = nullptr;
        // Order after any in-flight prior GPU reader on the same history slot
        // (e.g. afw_source_synthesizer on the capture queue falling back to
        // raw-XR synthesis on luke_synthesis_queue) instead of failing with
        // ERROR_BUSY. Async RIFE submits on its worker thread, so keep its
        // caller-thread acquire non-mutating on queue.
        ID3D12CommandQueue* const ordered_queue =
            (rife && nvidia_options.rife_async) ? nullptr : queue.Get();
        HRESULT result = history->acquire_consumer(
            ticket,
            &output_source->lease,
            &raw_resource,
            &raw_fence,
            ordered_queue);
        if (FAILED(result)) {
            return result;
        }
        output_source->ticket = ticket;
        output_source->resource.Attach(raw_resource);
        output_source->producer_fence.Attach(raw_fence);
        output_source->view_count = static_cast<UINT>(source_views.size());
        std::copy(
            source_views.begin(),
            source_views.end(),
            output_source->views.begin());
        if (!same_adapter(device.Get(), output_source->resource.Get()) ||
            !same_adapter(device.Get(), output_source->producer_fence.Get()) ||
            !copy_compatible(
                image_description,
                output_source->resource->GetDesc()) ||
            !compatible_view_format(
                output_source->resource->GetDesc().Format,
                view_format)) {
            history->cancel_consumer(output_source->lease);
            output_source->clear();
            return E_INVALIDARG;
        }
        return S_OK;
    }

    void create_source_views(
        WorkSlot& slot,
        ID3D12Resource* previous_resource,
        ID3D12Resource* current_resource,
        DXGI_FORMAT previous_view_format = DXGI_FORMAT_UNKNOWN,
        UINT descriptor_blocks = 0) noexcept {
        D3D12_SHADER_RESOURCE_VIEW_DESC description{};
        description.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        description.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        description.Texture2DArray.MostDetailedMip = 0;
        description.Texture2DArray.MipLevels = 1;
        description.Texture2DArray.FirstArraySlice = 0;
        description.Texture2DArray.ArraySize = image_description.DepthOrArraySize;
        description.Texture2DArray.PlaneSlice = 0;
        description.Texture2DArray.ResourceMinLODClamp = 0.0F;
        const D3D12_CPU_DESCRIPTOR_HANDLE start =
            slot.descriptor_heap->GetCPUDescriptorHandleForHeapStart();
        const UINT block_count = std::max<UINT>(image_description.DepthOrArraySize, descriptor_blocks);
        for (UINT block = 0; block < block_count; ++block) {
            const UINT base = block * kDescriptorBlockSize;
            if (block >= image_description.DepthOrArraySize) {
                // Shader-visible heaps cannot be copy sources. Populate valid
                // null views for the OFA-only slots this FG shader never reads.
                D3D12_SHADER_RESOURCE_VIEW_DESC null_view{};
                null_view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                null_view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                null_view.Texture2D.MipLevels = 1;
                for (UINT index = 2; index < kSrvDescriptorCount; ++index) {
                    if (index == 11U) {
                        D3D12_SHADER_RESOURCE_VIEW_DESC null_region{};
                        null_region.Format = DXGI_FORMAT_R32_TYPELESS;
                        null_region.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                        null_region.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                        null_region.Buffer.NumElements = kDepthRegionFloatsPerEye;
                        null_region.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
                        device->CreateShaderResourceView(nullptr, &null_region,
                            offset_cpu_handle(start, base + index, descriptor_increment));
                    } else if (index == 6U || index == 8U || index == 9U || index == 10U ||
                               index == 12U || index == 13U || index == 14U) {
                        D3D12_SHADER_RESOURCE_VIEW_DESC null_array{};
                        null_array.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                        null_array.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                        null_array.Texture2DArray.MipLevels = 1;
                        null_array.Texture2DArray.ArraySize = 1;
                        null_array.Format = index == 6U || index == 12U ? DXGI_FORMAT_R16G16_FLOAT
                            : index == 8U || index == 13U ? DXGI_FORMAT_R32_FLOAT
                            : index == 9U ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R8_UINT;
                        device->CreateShaderResourceView(nullptr, &null_array,
                            offset_cpu_handle(start, base + index, descriptor_increment));
                    } else {
                        null_view.Format = index == 3 || index == 5
                            ? (backend == D3D12OpticalFlowBackend::nvidia ? DXGI_FORMAT_R8_UINT : DXGI_FORMAT_R32_UINT)
                            : DXGI_FORMAT_R16G16_SINT;
                        device->CreateShaderResourceView(nullptr, &null_view,
                            offset_cpu_handle(start, base + index, descriptor_increment));
                    }
                }
                D3D12_UNORDERED_ACCESS_VIEW_DESC null_uav{};
                null_uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                null_uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
                for (UINT index = 0; index < kUavDescriptorCount; ++index)
                    device->CreateUnorderedAccessView(nullptr, nullptr, &null_uav,
                        offset_cpu_handle(start, base + kSrvDescriptorCount + index, descriptor_increment));
            }
            // Ordinary A/B are OpenXR images. Preserve the negotiated sRGB
            // decode even when their storage is typeless. Only raw FSR cinema
            // colour has a separate view contract, supplied explicitly below.
            description.Format = previous_view_format == DXGI_FORMAT_UNKNOWN
                ? view_format : previous_view_format;
            device->CreateShaderResourceView(
                previous_resource,
                &description,
                offset_cpu_handle(start, base, descriptor_increment));
            description.Format = view_format;
            device->CreateShaderResourceView(
                current_resource,
                &description,
                offset_cpu_handle(start, base + 1, descriptor_increment));
        }
    }

    [[nodiscard]] bool compatible_game_motion_resource(
        const DlssMotionVectorFrame& frame,
        ID3D12Resource* resource) const noexcept {
        return guide_resource_on_device(device.Get(),frame,resource,
            allow_luke_guide_device_alias);
    }

    [[nodiscard]] bool usable_foveated_inset(const DlssMotionVectorFrame& guide) const noexcept {
        if (!guide.foveated_inset || !guide.foveated_inset->motion_vectors) return false;
        const auto& in = *guide.foveated_inset;
        if (!compatible_game_motion_resource(in, in.motion_vectors.Get())) return false;
        const D3D12_RESOURCE_DESC desc = in.motion_vectors->GetDesc();
        if (motion_vector_view_format(desc.Format) == DXGI_FORMAT_UNKNOWN ||
            desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
            desc.MipLevels == 0 || in.motion_slice >= desc.DepthOrArraySize ||
            in.motion_width == 0 || in.motion_height == 0 ||
            static_cast<std::uint64_t>(in.motion_x) + in.motion_width > desc.Width ||
            static_cast<std::uint64_t>(in.motion_y) + in.motion_height > desc.Height) {
            return false;
        }
        const auto& r = guide.foveated_inset_output_rect;
        const auto& po = guide.foveated_inset_previous_origin;
        const auto& pe = guide.foveated_inset_previous_extent;
        return std::isfinite(r[0]) && std::isfinite(r[1]) &&
            std::isfinite(r[2]) && std::isfinite(r[3]) &&
            r[2] >= 1.0F && r[3] >= 1.0F &&
            std::isfinite(po[0]) && std::isfinite(po[1]) &&
            std::isfinite(pe[0]) && std::isfinite(pe[1]) &&
            pe[0] >= 1.0F && pe[1] >= 1.0F;
    }

    [[nodiscard]] HRESULT create_game_motion_views(
        WorkSlot& slot,
        const DlssMotionVectorSet& frames, UINT expected_eyes,
        std::span<const D3D12ReprojectionView> views = {}) noexcept {
        if (frames.eye_count == 0 ||
            frames.eye_count != expected_eyes ||
            frames.eye_count > kDlssMotionVectorEyeCount) {
            return E_INVALIDARG;
        }
        slot.fovea_uv_valid.fill(false);
        if (!slot.depth_regions) {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_UPLOAD;
            heap.CreationNodeMask = 1;
            heap.VisibleNodeMask = 1;
            D3D12_RESOURCE_DESC buffer{};
            buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            buffer.Width = kMaxReprojectionViews * kDepthRegionFloatsPerEye * sizeof(float);
            buffer.Height = 1;
            buffer.DepthOrArraySize = 1;
            buffer.MipLevels = 1;
            buffer.SampleDesc.Count = 1;
            buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            HRESULT made = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
                D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                IID_PPV_ARGS(slot.depth_regions.ReleaseAndGetAddressOf()));
            if (SUCCEEDED(made)) {
                made = slot.depth_regions->Map(0, nullptr,
                    reinterpret_cast<void**>(&slot.depth_regions_mapped));
            }
            if (FAILED(made)) {
                slot.depth_regions.Reset();
                slot.depth_regions_mapped = nullptr;
                return made;
            }
        }
        const D3D12_CPU_DESCRIPTOR_HANDLE start =
            slot.descriptor_heap->GetCPUDescriptorHandleForHeapStart();
        for (UINT eye = 0; eye < frames.eye_count; ++eye) {
            const auto& frame = frames.eyes[eye];
            if (!frame || !frame->motion_vectors ||
                !compatible_game_motion_resource(
                    *frame, frame->motion_vectors.Get())) {
                return E_INVALIDARG;
            }
            const D3D12_RESOURCE_DESC resource = frame->motion_vectors->GetDesc();
            const DXGI_FORMAT format = motion_vector_view_format(resource.Format);
            if (format == DXGI_FORMAT_UNKNOWN ||
                resource.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
                resource.MipLevels == 0 ||
                frame->motion_slice >= resource.DepthOrArraySize ||
                frame->motion_width == 0 || frame->motion_height == 0 ||
                static_cast<std::uint64_t>(frame->motion_x) +
                        frame->motion_width > resource.Width ||
                static_cast<std::uint64_t>(frame->motion_y) +
                        frame->motion_height > resource.Height) {
                return E_INVALIDARG;
            }
            D3D12_SHADER_RESOURCE_VIEW_DESC description{};
            description.Format = format;
            description.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            description.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            description.Texture2DArray.MostDetailedMip = 0;
            description.Texture2DArray.MipLevels = 1;
            description.Texture2DArray.FirstArraySlice = frame->motion_slice;
            description.Texture2DArray.ArraySize = 1;
            description.Texture2DArray.PlaneSlice = 0;
            device->CreateShaderResourceView(frame->motion_vectors.Get(), &description,
                offset_cpu_handle(start,
                    eye * kDescriptorBlockSize + 6U,
                    descriptor_increment));
            // The eye's depth at t8 for Hybrid's depth search, or a null view.
            D3D12_SHADER_RESOURCE_VIEW_DESC depth_description = description;
            depth_description.Format = DXGI_FORMAT_R32_FLOAT;
            depth_description.Texture2DArray.FirstArraySlice = 0;
            ID3D12Resource* depth = nullptr;
            if (usable_guide_depth(*frame) && compatible_game_motion_resource(*frame, frame->depth.Get())) {
                const D3D12_RESOURCE_DESC depth_resource = frame->depth->GetDesc();
                depth = frame->depth.Get();
                depth_description.Format = depth_view_format(depth_resource.Format);
                depth_description.Texture2DArray.FirstArraySlice =
                    frame->motion_slice < depth_resource.DepthOrArraySize ? frame->motion_slice : 0U;
            }
            device->CreateShaderResourceView(depth, &depth_description,
                offset_cpu_handle(start, eye * kDescriptorBlockSize + 8U, descriptor_increment));

            // Pack depth region + optional foveated inset geometry at t11, and
            // bind optional foveated inset motion (t12) and depth (t13).
            std::array<float, kDepthRegionFloatsPerEye> meta{};
            if (depth != nullptr) {
                const auto region = guide_depth_sample_rect(*frame);
                std::copy(region.begin(), region.end(), meta.begin());
            }
            D3D12_SHADER_RESOURCE_VIEW_DESC inset_mv_desc = description;
            inset_mv_desc.Format = DXGI_FORMAT_R16G16_FLOAT;
            inset_mv_desc.Texture2DArray.FirstArraySlice = 0;
            ID3D12Resource* inset_mv_res = nullptr;
            D3D12_SHADER_RESOURCE_VIEW_DESC inset_depth_desc = description;
            inset_depth_desc.Format = DXGI_FORMAT_R32_FLOAT;
            inset_depth_desc.Texture2DArray.FirstArraySlice = 0;
            ID3D12Resource* inset_depth_res = nullptr;
            if (usable_foveated_inset(*frame)) {
                const auto& inset = *frame->foveated_inset;
                const D3D12_RESOURCE_DESC mv_desc = inset.motion_vectors->GetDesc();
                inset_mv_res = inset.motion_vectors.Get();
                inset_mv_desc.Format = motion_vector_view_format(mv_desc.Format);
                inset_mv_desc.Texture2DArray.FirstArraySlice = inset.motion_slice;
                const bool has_inset_depth = usable_guide_depth(inset) &&
                    compatible_game_motion_resource(inset, inset.depth.Get());
                if (has_inset_depth) {
                    const D3D12_RESOURCE_DESC d_desc = inset.depth->GetDesc();
                    inset_depth_res = inset.depth.Get();
                    inset_depth_desc.Format = depth_view_format(d_desc.Format);
                    inset_depth_desc.Texture2DArray.FirstArraySlice =
                        inset.motion_slice < d_desc.DepthOrArraySize ? inset.motion_slice : 0U;
                }
                const auto& r = frame->foveated_inset_output_rect;
                const auto imr = guide_motion_sample_rect(inset);
                meta[4] = r[0]; meta[5] = r[1]; meta[6] = r[2]; meta[7] = r[3];
                meta[8] = imr[0]; meta[9] = imr[1]; meta[10] = imr[2]; meta[11] = imr[3];
                if (has_inset_depth) {
                    const auto idr = guide_depth_sample_rect(inset);
                    meta[12] = idr[0]; meta[13] = idr[1]; meta[14] = idr[2]; meta[15] = idr[3];
                }
                const float prev_ox = frame->foveated_inset_previous_origin[0];
                const float prev_oy = frame->foveated_inset_previous_origin[1];
                const float prev_ow = frame->foveated_inset_previous_extent[0];
                const float prev_oh = frame->foveated_inset_previous_extent[1];
                const float jx = inset.jittered ? (inset.jitter_x - inset.previous_jitter_x) : 0.0F;
                const float jy = inset.jittered ? (inset.jitter_y - inset.previous_jitter_y) : 0.0F;
                meta[16] = inset.scale_x * prev_ow / imr[2];
                meta[17] = inset.scale_y * prev_oh / imr[3];
                meta[18] = (prev_ox - r[0]) + jx;
                meta[19] = (prev_oy - r[1]) + jy;
                meta[20] = prev_ow - r[2];
                meta[21] = prev_oh - r[3];
                const std::uint32_t inset_flags = 1U | (has_inset_depth ? 2U : 0U) |
                    (has_inset_depth && inset.depth_inverted ? 4U : 0U) |
                    (frame->foveated_inset_only ? 8U : 0U);
                std::memcpy(&meta[22], &inset_flags, sizeof(inset_flags));
                meta[23] = 0.0F;
            }
            if (xrfg::foveated::is_synthesis_enabled()) {
                int physical_eye = static_cast<int>(eye);
                if (frames.eye_count == 1U && frames.resolved_eye >= 0) {
                    physical_eye = frames.resolved_eye;
                } else if (eye < views.size() &&
                           views[eye].logical_eye != std::numeric_limits<std::uint32_t>::max()) {
                    physical_eye = static_cast<int>(views[eye].logical_eye);
                }
                float disp[4]{};
                float feather[2]{};
                bool elliptical = false;
                if (xrfg::foveated::query_eye_region_if_loaded(
                        physical_eye, disp, feather, &elliptical)) {
                    const float pad_u = (std::max)(feather[0] * 0.5F, 0.04F);
                    const float pad_v = (std::max)(feather[1] * 0.5F, 0.04F);
                    const float u0 = std::clamp(disp[0] - pad_u, 0.0F, 1.0F);
                    const float v0 = std::clamp(disp[1] - pad_v, 0.0F, 1.0F);
                    const float u1 = std::clamp(disp[2] + pad_u, 0.0F, 1.0F);
                    const float v1 = std::clamp(disp[3] + pad_v, 0.0F, 1.0F);
                    meta[24] = u0;
                    meta[25] = v0;
                    meta[26] = u1;
                    meta[27] = v1;
                    const std::uint32_t fovea_flags = 1U | (elliptical ? 2U : 0U);
                    std::memcpy(&meta[28], &fovea_flags, sizeof(fovea_flags));
                    if (eye < kMaxReprojectionViews) {
                        slot.fovea_uv_bounds[eye] = {u0, v0, u1, v1};
                        slot.fovea_uv_valid[eye] = true;
                        slot.fovea_physical_eye[eye] = physical_eye;
                    }
                }
            }
            device->CreateShaderResourceView(inset_mv_res, &inset_mv_desc,
                offset_cpu_handle(start, eye * kDescriptorBlockSize + 12U, descriptor_increment));
            device->CreateShaderResourceView(inset_depth_res, &inset_depth_desc,
                offset_cpu_handle(start, eye * kDescriptorBlockSize + 13U, descriptor_increment));

            std::memcpy(slot.depth_regions_mapped + eye * kDepthRegionFloatsPerEye,
                meta.data(), sizeof(meta));
            D3D12_SHADER_RESOURCE_VIEW_DESC region_view{};
            region_view.Format = DXGI_FORMAT_R32_TYPELESS;
            region_view.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            region_view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            region_view.Buffer.FirstElement = eye * kDepthRegionFloatsPerEye;
            region_view.Buffer.NumElements = kDepthRegionFloatsPerEye;
            region_view.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
            device->CreateShaderResourceView(slot.depth_regions.Get(), &region_view,
                offset_cpu_handle(start, eye * kDescriptorBlockSize + 11U, descriptor_increment));
        }
        return S_OK;
    }

    // The game's depth in a view the depth search can read, from its
    // resource format (0.2 V505).
    [[nodiscard]] static DXGI_FORMAT depth_view_format(DXGI_FORMAT format) noexcept {
        switch (format) {
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_FLOAT:
            return DXGI_FORMAT_R32_FLOAT;
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
            return DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
            return DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_UNORM:
            return DXGI_FORMAT_R16_UNORM;
        default:
            return DXGI_FORMAT_UNKNOWN;
        }
    }

    // Depth the search can use: a readable format.
    [[nodiscard]] static bool usable_guide_depth(const DlssMotionVectorFrame& frame) noexcept {
        // Depth has a size of its own: Ready or Not's vectors are at the
        // output's resolution and its depth at the render's.
        return frame.depth && depth_view_format(frame.depth->GetDesc().Format) != DXGI_FORMAT_UNKNOWN &&
            frame.depth_width != 0 && frame.depth_height != 0;
    }

    // The hybrid composition's guide constants: the DLSS output rectangle
    // packed 16 bits a value, the flow keeping its own constants. Bit 15:
    // the guide's depth is at t8; bit 31: it is inverted (0.2 V505). Output
    // sizes stay below 32768.
    void apply_hybrid_guide_constants(SynthesisParameters& parameters,
        const DlssMotionVectorFrame& guide) const noexcept {
        const bool depth = usable_guide_depth(guide) && compatible_game_motion_resource(guide, guide.depth.Get());
        parameters.use_game_motion = guide.output_x | (guide.output_y << 16U);
        parameters.game_motion_padding = (guide.output_width & 0x7FFFU) |
            ((guide.output_height & 0x7FFFU) << 16U) | (depth ? 0x8000U : 0U) |
            (depth && guide.depth_inverted ? 0x80000000U : 0U);
        parameters.game_motion_rect = guide_motion_sample_rect(guide);
        parameters.game_motion_scale = {
            guide.scale_x * static_cast<float>(guide.output_width) /
                parameters.game_motion_rect[2],
            guide.scale_y * static_cast<float>(guide.output_height) /
                parameters.game_motion_rect[3]};
        parameters.game_motion_jitter_delta = guide.jittered
            ? std::array<float, 2>{guide.jitter_x - guide.previous_jitter_x,
                                   guide.jitter_y - guide.previous_jitter_y}
            : std::array<float, 2>{};
        if (usable_foveated_inset(guide)) parameters.synthesis_flags |= kFoveatedInsetFlag;
        else parameters.synthesis_flags &= ~kFoveatedInsetFlag;
    }

    // Split a Hybrid draw into non-overlapping periphery strips (running the
    // lighter non-foveated PSO) and a single expanded inset scissor rect
    // (running the foveated PSO). When synthetic_camera_turned[output] is true,
    // project the expanded Frame-B inset box into Camera C via the inverse
    // quaternion so the split stays active during head rotation too.
    void draw_hybrid_view_with_foveated_scissor(
        ID3D12GraphicsCommandList* draw_commands,
        ID3D12PipelineState*& active_pipeline,
        ID3D12PipelineState* periph_pipeline,
        ID3D12PipelineState* fov_pipeline,
        const DlssMotionVectorFrame* guide,
        const D3D12ReprojectionView& target_view,
        UINT output,
        UINT view_index,
        const std::array<float, 4>* fovea_uv = nullptr,
        int fovea_physical_eye = -1) const noexcept {
        const auto bind_pso = [&](ID3D12PipelineState* pso) noexcept {
            if (pso && pso != active_pipeline) {
                draw_commands->SetPipelineState(pso);
                active_pipeline = pso;
            }
        };
        const UINT tex_w = static_cast<UINT>(image_description.Width);
        const UINT tex_h = image_description.Height;
        const D3D12ImageRect eye = resolved_rect(target_view.image_rect, tex_w, tex_h);
        const D3D12_VIEWPORT viewport{
            static_cast<float>(eye.offset_x),
            static_cast<float>(eye.offset_y),
            static_cast<float>(eye.width),
            static_cast<float>(eye.height),
            0.0F,
            1.0F,
        };
        const D3D12_RECT eye_scissor{
            static_cast<LONG>(eye.offset_x),
            static_cast<LONG>(eye.offset_y),
            static_cast<LONG>(eye.offset_x + eye.width),
            static_cast<LONG>(eye.offset_y + eye.height),
        };
        draw_commands->RSSetViewports(1, &viewport);

        const bool has_inset = guide && usable_foveated_inset(*guide);
        const bool has_fovea_split = !has_inset && fovea_uv != nullptr;
        if ((!has_inset && !has_fovea_split) || !periph_pipeline || !fov_pipeline || periph_pipeline == fov_pipeline) {
            bind_pso(has_inset ? fov_pipeline : periph_pipeline);
            draw_commands->RSSetScissorRects(1, &eye_scissor);
            draw_commands->DrawInstanced(3, 1, 0, 0);
            return;
        }

        const float ex0 = static_cast<float>(eye.offset_x);
        const float ey0 = static_cast<float>(eye.offset_y);
        const float ex1 = static_cast<float>(eye.offset_x + eye.width);
        const float ey1 = static_cast<float>(eye.offset_y + eye.height);
        float bx0 = ex0, by0 = ey0, bx1 = ex1, by1 = ey1;
        if (has_inset) {
            const float min_dim = static_cast<float>(std::min(eye.width, eye.height));
            const float margin = std::min(64.0F, min_dim * 0.125F);
            const auto& r = guide->foveated_inset_output_rect;
            bx0 = std::clamp(std::floor(r[0] - margin), ex0, ex1);
            by0 = std::clamp(std::floor(r[1] - margin), ey0, ey1);
            bx1 = std::clamp(std::ceil(r[0] + r[2] + margin), ex0, ex1);
            by1 = std::clamp(std::ceil(r[1] + r[3] + margin), ey0, ey1);
        } else {
            bx0 = std::clamp(std::floor(ex0 + (*fovea_uv)[0] * static_cast<float>(eye.width)), ex0, ex1);
            by0 = std::clamp(std::floor(ey0 + (*fovea_uv)[1] * static_cast<float>(eye.height)), ey0, ey1);
            bx1 = std::clamp(std::ceil(ex0 + (*fovea_uv)[2] * static_cast<float>(eye.width)), ex0, ex1);
            by1 = std::clamp(std::ceil(ey0 + (*fovea_uv)[3] * static_cast<float>(eye.height)), ey0, ey1);
        }

        D3D12_RECT fov_scissor = eye_scissor;
        if (!synthetic_camera_turned[output]) {
            fov_scissor = D3D12_RECT{
                static_cast<LONG>(bx0),
                static_cast<LONG>(by0),
                static_cast<LONG>(bx1),
                static_cast<LONG>(by1),
            };
        } else {
            const auto& q = synthetic_camera_rotations[output][std::min(view_index, kMaxReprojectionViews - 1U)];
            const Quaternion q_fwd{q[0], q[1], q[2], q[3]};
            const Quaternion q_inv{-q[0], -q[1], -q[2], q[3]};
            const auto tangents = fov_tangents(target_view.fov);
            const float tan_w = tangents[1] - tangents[0];
            const float tan_h = tangents[3] - tangents[2];
            bool ok = std::fabs(tan_w) > 1.0e-7F && std::fabs(tan_h) > 1.0e-7F &&
                eye.width > 0 && eye.height > 0;
            float min_cx = ex1, min_cy = ey1, max_cx = ex0, max_cy = ey0;
            const float xs[3] = {bx0, 0.5F * (bx0 + bx1), bx1};
            const float ys[3] = {by0, 0.5F * (by0 + by1), by1};
            for (int iy = 0; iy < 3 && ok; ++iy) {
                for (int ix = 0; ix < 3 && ok; ++ix) {
                    const float uvx = (xs[ix] - ex0 + 0.5F) / static_cast<float>(eye.width);
                    const float uvy = (ys[iy] - ey0 + 0.5F) / static_cast<float>(eye.height);
                    const Quaternion ray{
                        tangents[0] + uvx * tan_w,
                        tangents[2] + uvy * tan_h,
                        -1.0F,
                        0.0F,
                    };
                    const Quaternion turned = multiply(multiply(q_inv, ray), q_fwd);
                    if (turned.z >= -1.0e-5F) {
                        ok = false;
                        break;
                    }
                    const float inv_z = 1.0F / (-turned.z);
                    const float cu = (turned.x * inv_z - tangents[0]) / tan_w;
                    const float cv = (turned.y * inv_z - tangents[2]) / tan_h;
                    const float cx = ex0 + cu * static_cast<float>(eye.width) - 0.5F;
                    const float cy = ey0 + cv * static_cast<float>(eye.height) - 0.5F;
                    min_cx = std::min(min_cx, cx);
                    min_cy = std::min(min_cy, cy);
                    max_cx = std::max(max_cx, cx);
                    max_cy = std::max(max_cy, cy);
                }
            }
            if (ok) {
                fov_scissor = D3D12_RECT{
                    static_cast<LONG>(std::clamp(std::floor(min_cx - 2.0F), ex0, ex1)),
                    static_cast<LONG>(std::clamp(std::floor(min_cy - 2.0F), ey0, ey1)),
                    static_cast<LONG>(std::clamp(std::ceil(max_cx + 2.0F), ex0, ex1)),
                    static_cast<LONG>(std::clamp(std::ceil(max_cy + 2.0F), ey0, ey1)),
                };
            }
        }

        const bool has_fov = fov_scissor.left < fov_scissor.right &&
            fov_scissor.top < fov_scissor.bottom;
        const bool fov_covers_eye = has_fov &&
            fov_scissor.left <= eye_scissor.left && fov_scissor.top <= eye_scissor.top &&
            fov_scissor.right >= eye_scissor.right && fov_scissor.bottom >= eye_scissor.bottom;
        if (fov_covers_eye) {
            bind_pso(fov_pipeline);
            draw_commands->RSSetScissorRects(1, &eye_scissor);
            draw_commands->DrawInstanced(3, 1, 0, 0);
            return;
        }
        if (!has_fov) {
            bind_pso(periph_pipeline);
            draw_commands->RSSetScissorRects(1, &eye_scissor);
            draw_commands->DrawInstanced(3, 1, 0, 0);
            return;
        }

        const std::array<D3D12_RECT, 4> strips{{
            {eye_scissor.left, eye_scissor.top, eye_scissor.right, fov_scissor.top},
            {eye_scissor.left, fov_scissor.bottom, eye_scissor.right, eye_scissor.bottom},
            {eye_scissor.left, fov_scissor.top, fov_scissor.left, fov_scissor.bottom},
            {fov_scissor.right, fov_scissor.top, eye_scissor.right, fov_scissor.bottom},
        }};
        bind_pso(periph_pipeline);
        for (const D3D12_RECT& strip : strips) {
            if (strip.left < strip.right && strip.top < strip.bottom) {
                draw_commands->RSSetScissorRects(1, &strip);
                draw_commands->DrawInstanced(3, 1, 0, 0);
            }
        }
        bind_pso(fov_pipeline);
        draw_commands->RSSetScissorRects(1, &fov_scissor);
        draw_commands->DrawInstanced(3, 1, 0, 0);
        draw_commands->RSSetScissorRects(1, &eye_scissor);
        if (has_fovea_split && bridge_flight_logger().enabled()) {
            const int log_eye = fovea_physical_eye == 1 ? 1 : 0;
            static std::array<std::atomic_uint64_t, 2> last_log_ms{};
            const std::uint64_t now = GetTickCount64();
            std::uint64_t prev = last_log_ms[log_eye].load(std::memory_order_relaxed);
            if (now >= prev + 1000ULL &&
                last_log_ms[log_eye].compare_exchange_strong(prev, now, std::memory_order_relaxed)) {
                const auto u0 = static_cast<std::uint64_t>(std::clamp((*fovea_uv)[0] * 1000.0F, 0.0F, 1000.0F));
                const auto v0 = static_cast<std::uint64_t>(std::clamp((*fovea_uv)[1] * 1000.0F, 0.0F, 1000.0F));
                const auto u1 = static_cast<std::uint64_t>(std::clamp((*fovea_uv)[2] * 1000.0F, 0.0F, 1000.0F));
                const auto v1 = static_cast<std::uint64_t>(std::clamp((*fovea_uv)[3] * 1000.0F, 0.0F, 1000.0F));
                const std::uint64_t packed_uv = (u0 << 48) | (v0 << 32) | (u1 << 16) | v1;
                const std::uint64_t fov_w = static_cast<std::uint64_t>(fov_scissor.right - fov_scissor.left);
                const std::uint64_t fov_h = static_cast<std::uint64_t>(fov_scissor.bottom - fov_scissor.top);
                bridge_flight_logger().event(BridgeFlightOperation::embedded_configuration, 872,
                    static_cast<std::uint64_t>(log_eye), packed_uv, (fov_w << 32) | fov_h);
            }
        }
    }

    // The guide eye a view's composition reads.
    [[nodiscard]] UINT hybrid_guide_eye(const DlssMotionVectorSet& guides, UINT view_index,
        UINT slice, std::size_t view_count) const noexcept {
        return image_description.DepthOrArraySize == 1 && guides.eye_count == view_count
            ? view_index : slice;
    }

    // Hybrid's depth search runs: the setting on, not disabled for a test.
    [[nodiscard]] static bool depth_search_requested() noexcept {
        return hybrid_depth_search_enabled() &&
            GetEnvironmentVariableW(L"XRFG_DISABLE_DEPTH_SPLAT", nullptr, 0) == 0;
    }

    // Transition all guide motion textures (peripheral + optional foveated
    // inset) to/from shader-read state, deduplicating shared resources.
    void guide_motion_barriers(ID3D12GraphicsCommandList* list, const DlssMotionVectorSet& guides,
        bool to_read) const noexcept {
        std::array<ID3D12Resource*, kDlssMotionVectorEyeCount * 2U> seen{};
        UINT seen_count = 0;
        const auto emit = [&](ID3D12Resource* res, D3D12_RESOURCE_STATES state) {
            if (!res || state == kShaderReadState) return;
            for (UINT i = 0; i < seen_count; ++i) if (seen[i] == res) return;
            if (seen_count < seen.size()) seen[seen_count++] = res;
            const auto barrier = to_read
                ? transition_barrier(res, state, kShaderReadState)
                : transition_barrier(res, kShaderReadState, state);
            list->ResourceBarrier(1, &barrier);
        };
        for (UINT eye = 0; eye < guides.eye_count; ++eye) {
            const auto& guide = guides.eyes[eye];
            if (!guide) continue;
            emit(guide->motion_vectors.Get(), guide->resource_state);
            if (usable_foveated_inset(*guide)) {
                emit(guide->foveated_inset->motion_vectors.Get(), guide->foveated_inset->resource_state);
            }
        }
    }

    // The guides' depth joins their motion's barriers while the search runs.
    void guide_depth_barriers(ID3D12GraphicsCommandList* list, const DlssMotionVectorSet& guides,
        bool to_read) const noexcept {
        std::array<ID3D12Resource*, kDlssMotionVectorEyeCount * 2U> seen{};
        UINT seen_count = 0;
        const auto emit = [&](const DlssMotionVectorFrame& g) {
            if (!usable_guide_depth(g) || !compatible_game_motion_resource(g, g.depth.Get()) ||
                g.depth_resource_state == kShaderReadState) return;
            ID3D12Resource* res = g.depth.Get();
            for (UINT i = 0; i < seen_count; ++i) if (seen[i] == res) return;
            if (seen_count < seen.size()) seen[seen_count++] = res;
            const auto barrier = to_read
                ? transition_barrier(res, g.depth_resource_state, kShaderReadState)
                : transition_barrier(res, kShaderReadState, g.depth_resource_state);
            list->ResourceBarrier(1, &barrier);
        };
        for (UINT eye = 0; eye < guides.eye_count; ++eye) {
            const auto& guide = guides.eyes[eye];
            if (!guide) continue;
            emit(*guide);
            if (usable_foveated_inset(*guide)) emit(*guide->foveated_inset);
        }
    }

    // 0.2 V555: the depth search's midpoint splat (frame_synthesis.hlsl,
    // BuildDepthSplat) for each view's eye whose guide brings depth, recorded
    // on `list` before the pair's draws, which find it at t9 of the eye's
    // block, a slice per synthetic output. The guides' vectors and depth are
    // readable. Per eye the flags its draws carry, 0 where there is none.
    void drain_retired_splat_resources() noexcept {
        if (retired_splat_resources.empty() || !fence) return;
        const auto completed = fence->GetCompletedValue();
        if (completed == UINT64_MAX) {
            retired_splat_resources.clear();
            return;
        }
        std::erase_if(retired_splat_resources, [&](const RetiredSplatResource& item) {
            return item.fence_value <= completed;
        });
    }

    void retire_splat_resource(ComPtr<ID3D12Resource>& resource) noexcept {
        if (!resource) return;
        const auto completed = fence ? fence->GetCompletedValue() : last_submitted_fence_value;
        if (completed != UINT64_MAX && completed < last_submitted_fence_value) {
            try {
                retired_splat_resources.push_back({std::move(resource), last_submitted_fence_value});
                return;
            } catch (...) {}
        }
        resource.Reset();
    }

    void release_depth_splat_if_disabled(bool enabled) noexcept {
        drain_retired_splat_resources();
        if (enabled) return;
        if (depth_splat) {
            retire_splat_resource(depth_splat);
            depth_splat_width = depth_splat_height = depth_splat_slices = 0;
            depth_splat_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
        if (graze_mask) {
            retire_splat_resource(graze_mask);
            graze_mask_width = graze_mask_height = graze_mask_slices = 0;
            graze_mask_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
    }

    // Overwrite stale depth_splat (t9/u0) and graze_mask (t14/u1) descriptors
    // in an idle WorkSlot's shader-visible heap whenever depth splat is skipped
    // or disabled, so no draw binds descriptors referencing retired resources.
    void clear_depth_splat_descriptors(WorkSlot& slot) noexcept {
        if (!slot.has_splat_descriptors || !slot.descriptor_heap) return;
        const D3D12_CPU_DESCRIPTOR_HANDLE cpu_start =
            slot.descriptor_heap->GetCPUDescriptorHandleForHeapStart();
        D3D12_SHADER_RESOURCE_VIEW_DESC null_array{};
        null_array.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        null_array.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        null_array.Texture2DArray.MipLevels = 1;
        null_array.Texture2DArray.ArraySize = 1;
        for (UINT eye = 0; eye < kMaxReprojectionViews; ++eye) {
            null_array.Format = DXGI_FORMAT_R32_UINT;
            device->CreateShaderResourceView(nullptr, &null_array,
                offset_cpu_handle(cpu_start, eye * kDescriptorBlockSize + 9U, descriptor_increment));
            null_array.Format = DXGI_FORMAT_R8_UINT;
            device->CreateShaderResourceView(nullptr, &null_array,
                offset_cpu_handle(cpu_start, eye * kDescriptorBlockSize + 14U, descriptor_increment));
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC null_splat{};
        null_splat.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        null_splat.Texture2DArray.ArraySize = 1;
        for (UINT index = 0; index < kMaxReprojectionViews * kUavDescriptorCount; ++index) {
            null_splat.Format = (index % kUavDescriptorCount) == 1U
                ? DXGI_FORMAT_R8_UINT : DXGI_FORMAT_R32_UINT;
            device->CreateUnorderedAccessView(nullptr, nullptr, &null_splat,
                offset_cpu_handle(cpu_start, kSplatDescriptorBase + index, descriptor_increment));
        }
        slot.has_splat_descriptors = false;
    }

    struct DepthSplatEyePlan {
        SynthesisParameters parameters{};
        UINT columns{}, rows{}, first_slice{}, slices{};
        UINT graze_first_slice{}, graze_slices{};
        bool has_inset{};
        bool inset_only{};
        UINT inset_columns{}, inset_rows{};
    };
    struct DepthSplatPlan {
        std::array<UINT, kMaxReprojectionViews> flags{};
        std::array<DepthSplatEyePlan, kMaxReprojectionViews> eyes{};
        std::array<bool, kMaxReprojectionViews> built{};
        bool active{};
    };

    void record_depth_splat_output(
        WorkSlot& slot,
        ID3D12GraphicsCommandList* list,
        const DepthSplatPlan& plan,
        UINT output_index) noexcept {
        if (!plan.active || !depth_splat || !depth_splat_clear_pipeline || !depth_splat_build_pipeline) {
            return;
        }
        const D3D12_GPU_DESCRIPTOR_HANDLE gpu_start =
            slot.descriptor_heap->GetGPUDescriptorHandleForHeapStart();
        if (depth_splat_state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            const auto to_uav = transition_barrier(
                depth_splat.Get(), depth_splat_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            list->ResourceBarrier(1, &to_uav);
            depth_splat_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
        ID3D12DescriptorHeap* heaps[] = {slot.descriptor_heap.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(root_signature.Get());
        const UINT packed_frac = packed_synthesis_fraction(synthetic_output_fraction(output_index));
        const auto bind = [&](UINT eye, bool inset_pass) {
            SynthesisParameters parameters = plan.eyes[eye].parameters;
            // outputs=1, output=1 signals sequential slice-0 refresh while preserving slice 1 (Frame A).
            parameters.synthesis_flags =
                (parameters.synthesis_flags & 0xFF0000FFU &
                 ~(kDepthSplatOutputsMask | kDepthSplatOutputMask | kDepthSplatInsetPassFlag)) |
                packed_frac |
                (1U << kDepthSplatOutputsShift) |
                (1U << kDepthSplatOutputShift) |
                (inset_pass ? kDepthSplatInsetPassFlag : 0U);
            list->SetComputeRootDescriptorTable(0,
                offset_gpu_handle(gpu_start, eye * kDescriptorBlockSize, descriptor_increment));
            list->SetComputeRootDescriptorTable(1,
                offset_gpu_handle(gpu_start, kSplatDescriptorBase + eye * kUavDescriptorCount,
                    descriptor_increment));
            list->SetComputeRoot32BitConstants(2, kSynthesisConstantCount, &parameters, 0);
        };
        list->SetPipelineState(depth_splat_clear_pipeline.Get());
        for (UINT eye = 0; eye < kMaxReprojectionViews; ++eye) {
            if (!plan.built[eye]) continue;
            if (!plan.eyes[eye].inset_only) {
                bind(eye, false);
                list->Dispatch((plan.eyes[eye].columns + 7U) / 8U, (plan.eyes[eye].rows + 7U) / 8U, 1);
            }
            if (plan.eyes[eye].has_inset) {
                bind(eye, true);
                list->Dispatch((plan.eyes[eye].inset_columns + 7U) / 8U, (plan.eyes[eye].inset_rows + 7U) / 8U, 1);
            }
        }
        D3D12_RESOURCE_BARRIER cleared{};
        cleared.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        cleared.UAV.pResource = depth_splat.Get();
        list->ResourceBarrier(1, &cleared);
        list->SetPipelineState(depth_splat_build_pipeline.Get());
        for (UINT eye = 0; eye < kMaxReprojectionViews; ++eye) {
            if (!plan.built[eye]) continue;
            if (!plan.eyes[eye].inset_only) {
                bind(eye, false);
                list->Dispatch((plan.eyes[eye].columns + 6U) / 8U, (plan.eyes[eye].rows + 6U) / 8U, 1);
            }
            if (plan.eyes[eye].has_inset) {
                bind(eye, true);
                list->Dispatch((plan.eyes[eye].inset_columns + 6U) / 8U, (plan.eyes[eye].inset_rows + 6U) / 8U, 1);
            }
        }
        const auto to_srv = transition_barrier(
            depth_splat.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kShaderReadState);
        list->ResourceBarrier(1, &to_srv);
        depth_splat_state = kShaderReadState;
    }

    [[nodiscard]] DepthSplatPlan record_depth_splat(
        WorkSlot& slot, ID3D12GraphicsCommandList* list, const DlssMotionVectorSet& guides,
        const SynthesisParameters& draw_parameters,
        std::span<const D3D12ReprojectionView> target_views) noexcept {
        drain_retired_splat_resources();
        DepthSplatPlan plan{};
        if (!depth_splat_clear_pipeline || !depth_splat_build_pipeline) {
            clear_depth_splat_descriptors(slot);
            return plan;
        }
        auto& eyes = plan.eyes;
        auto& built = plan.built;
        const UINT outputs = synthetic_output_count();
        // Always allocate 2 slices per eye: slice 0 holds the active output's
        // splat (reused sequentially across outputs 1..N-1 in 3X..6X) and
        // slice 1 holds Frame A (t = 0) built once per source pair.
        constexpr UINT slices_per_eye = 2U;
        UINT slice_count = 0;
        UINT graze_slice_count = 0;
        UINT width = 0, height = 0;
        for (UINT view_index = 0; view_index < static_cast<UINT>(target_views.size()); ++view_index) {
            const UINT slice = resolved_array_slice(target_views[view_index], view_index,
                target_views.size(), image_description.DepthOrArraySize);
            const UINT eye = hybrid_guide_eye(guides, view_index, slice, target_views.size());
            if (eye >= kMaxReprojectionViews || eye >= guides.eye_count || !guides.eyes[eye] ||
                built[eye]) continue;
            const auto& guide = *guides.eyes[eye];
            if (!guide.motion_vectors || guide.output_width == 0 || guide.output_height == 0) continue;
            if (!usable_guide_depth(guide) || !compatible_game_motion_resource(guide, guide.depth.Get())) continue;
            DepthSplatEyePlan& splat = eyes[eye];
            splat.parameters = draw_parameters;
            apply_hybrid_guide_constants(splat.parameters, guide);
            splat.parameters.slice = eye;
            splat.parameters.view_index = view_index;
            // Its grid, depth_splat_extent: the smaller of depth and the vectors.
            const auto depth_rect = guide_depth_rect(guide);
            const auto motion_rect = guide_motion_rect(guide);
            const float grid_width = std::min(depth_rect[2], motion_rect[2]);
            const float grid_height = std::min(depth_rect[3], motion_rect[3]);
            if (!(grid_width >= 1.0F) || !(grid_height >= 1.0F) ||
                grid_width > 16384.0F || grid_height > 16384.0F) continue;
            splat.columns = static_cast<UINT>(std::ceil(grid_width)) + 1U;
            splat.rows = static_cast<UINT>(std::ceil(grid_height)) + 1U;
            splat.first_slice = slice_count;
            splat.slices = slices_per_eye;
            splat.graze_first_slice = graze_slice_count;
            splat.graze_slices = 1U;
            // If this eye also carries a foveated inset with depth, allocate a
            // second bank of slices at the inset's native grid resolution.
            if (usable_foveated_inset(guide) && usable_guide_depth(*guide.foveated_inset) &&
                compatible_game_motion_resource(*guide.foveated_inset, guide.foveated_inset->depth.Get())) {
                const auto idr = guide_depth_rect(*guide.foveated_inset);
                const auto imr = guide_motion_rect(*guide.foveated_inset);
                const float iw = std::min(idr[2], imr[2]);
                const float ih = std::min(idr[3], imr[3]);
                if (iw >= 1.0F && ih >= 1.0F && iw <= 16384.0F && ih <= 16384.0F) {
                    splat.has_inset = true;
                    splat.inset_only = guide.foveated_inset_only;
                    splat.inset_columns = static_cast<UINT>(std::ceil(iw)) + 1U;
                    splat.inset_rows = static_cast<UINT>(std::ceil(ih)) + 1U;
                    splat.slices = slices_per_eye * 2U;
                    splat.graze_slices = 2U;
                }
            }
            if (guide.foveated_inset_only && !splat.has_inset) continue;
            slice_count += splat.slices;
            graze_slice_count += splat.graze_slices;
            width = std::max(width, std::max(splat.columns, splat.inset_columns));
            height = std::max(height, std::max(splat.rows, splat.inset_rows));
            built[eye] = true;
        }
        if (slice_count == 0) {
            clear_depth_splat_descriptors(slot);
            return plan;
        }
        if (!depth_splat || depth_splat_width < width ||
            depth_splat_height < height || depth_splat_slices != slice_count) {
            const D3D12_HEAP_PROPERTIES heap = default_heap_properties(0);
            D3D12_RESOURCE_DESC texture{};
            texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            texture.Width = std::max(width, depth_splat_width);
            texture.Height = std::max(height, depth_splat_height);
            texture.DepthOrArraySize = static_cast<UINT16>(slice_count);
            texture.MipLevels = 1;
            texture.Format = DXGI_FORMAT_R32_UINT;
            texture.SampleDesc.Count = 1;
            texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            ComPtr<ID3D12Resource> splat;
            if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &texture,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(splat.GetAddressOf())))) {
                clear_depth_splat_descriptors(slot);
                return plan;
            }
            splat->SetName(L"OFXR Depth Splat");
            retire_splat_resource(depth_splat);
            depth_splat = std::move(splat);
            depth_splat_width = static_cast<UINT>(texture.Width);
            depth_splat_height = texture.Height;
            depth_splat_slices = texture.DepthOrArraySize;
            depth_splat_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
        if (!graze_mask || graze_mask_width < width ||
            graze_mask_height < height || graze_mask_slices != graze_slice_count) {
            const D3D12_HEAP_PROPERTIES heap = default_heap_properties(0);
            D3D12_RESOURCE_DESC texture{};
            texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            texture.Width = std::max(width, graze_mask_width);
            texture.Height = std::max(height, graze_mask_height);
            texture.DepthOrArraySize = static_cast<UINT16>(graze_slice_count);
            texture.MipLevels = 1;
            texture.Format = DXGI_FORMAT_R8_UINT;
            texture.SampleDesc.Count = 1;
            texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            ComPtr<ID3D12Resource> mask;
            if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &texture,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(mask.GetAddressOf())))) {
                clear_depth_splat_descriptors(slot);
                return plan;
            }
            mask->SetName(L"OFXR Graze Mask");
            retire_splat_resource(graze_mask);
            graze_mask = std::move(mask);
            graze_mask_width = static_cast<UINT>(texture.Width);
            graze_mask_height = texture.Height;
            graze_mask_slices = texture.DepthOrArraySize;
            graze_mask_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }

        const D3D12_CPU_DESCRIPTOR_HANDLE cpu_start = slot.descriptor_heap->GetCPUDescriptorHandleForHeapStart();
        const D3D12_GPU_DESCRIPTOR_HANDLE gpu_start = slot.descriptor_heap->GetGPUDescriptorHandleForHeapStart();
        D3D12_SHADER_RESOURCE_VIEW_DESC eye_view{};
        eye_view.Format = DXGI_FORMAT_R32_UINT;
        eye_view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        eye_view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        eye_view.Texture2DArray.MipLevels = 1;
        D3D12_UNORDERED_ACCESS_VIEW_DESC eye_uav{};
        eye_uav.Format = DXGI_FORMAT_R32_UINT;
        eye_uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        D3D12_SHADER_RESOURCE_VIEW_DESC graze_view = eye_view;
        graze_view.Format = DXGI_FORMAT_R8_UINT;
        D3D12_UNORDERED_ACCESS_VIEW_DESC graze_uav = eye_uav;
        graze_uav.Format = DXGI_FORMAT_R8_UINT;
        for (UINT eye = 0; eye < kMaxReprojectionViews; ++eye) {
            // The draw's t9: this eye's slices (one per output plus Frame A,
            // doubled when a foveated inset depth bank is present), or nothing.
            auto* resource = built[eye] ? depth_splat.Get() : nullptr;
            const UINT eye_slices = built[eye] ? eyes[eye].slices : slices_per_eye;
            eye_view.Texture2DArray.FirstArraySlice = eyes[eye].first_slice;
            eye_view.Texture2DArray.ArraySize = eye_slices;
            device->CreateShaderResourceView(resource, &eye_view,
                offset_cpu_handle(cpu_start, eye * kDescriptorBlockSize + 9U, descriptor_increment));
            eye_uav.Texture2DArray.FirstArraySlice = eyes[eye].first_slice;
            eye_uav.Texture2DArray.ArraySize = eye_slices;
            device->CreateUnorderedAccessView(resource, nullptr, &eye_uav,
                offset_cpu_handle(cpu_start, kSplatDescriptorBase + eye * kUavDescriptorCount,
                    descriptor_increment));
            // The draw's t14 and compute's u1: this eye's precomputed graze mask.
            auto* graze_resource = built[eye] ? graze_mask.Get() : nullptr;
            const UINT g_slices = built[eye] ? eyes[eye].graze_slices : 1U;
            graze_view.Texture2DArray.FirstArraySlice = eyes[eye].graze_first_slice;
            graze_view.Texture2DArray.ArraySize = g_slices;
            device->CreateShaderResourceView(graze_resource, &graze_view,
                offset_cpu_handle(cpu_start, eye * kDescriptorBlockSize + 14U, descriptor_increment));
            graze_uav.Texture2DArray.FirstArraySlice = eyes[eye].graze_first_slice;
            graze_uav.Texture2DArray.ArraySize = g_slices;
            device->CreateUnorderedAccessView(graze_resource, nullptr, &graze_uav,
                offset_cpu_handle(cpu_start, kSplatDescriptorBase + eye * kUavDescriptorCount + 1U,
                    descriptor_increment));
        }
        slot.has_splat_descriptors = true;

        dred_marker(list, "OFXR depth splat begin");
        std::array<D3D12_RESOURCE_BARRIER, 2> to_uav{};
        UINT to_uav_count = 0;
        if (depth_splat_state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            to_uav[to_uav_count++] = transition_barrier(depth_splat.Get(),
                depth_splat_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        if (graze_mask_state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            to_uav[to_uav_count++] = transition_barrier(graze_mask.Get(),
                graze_mask_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        if (to_uav_count > 0) {
            list->ResourceBarrier(to_uav_count, to_uav.data());
        }
        ID3D12DescriptorHeap* heaps[] = {slot.descriptor_heap.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(root_signature.Get());
        // Initial fused pass builds slice 0 (output 0 at fraction 0), slice 1
        // (Frame A at t = 0), and graze_mask in a single dispatch. Subsequent
        // outputs in 3X..6X refresh slice 0 sequentially via record_depth_splat_output.
        const auto bind = [&](UINT eye, bool inset_pass) {
            SynthesisParameters parameters = eyes[eye].parameters;
            const UINT packed_frac = packed_synthesis_fraction(synthetic_output_fraction(0));
            parameters.synthesis_flags =
                (parameters.synthesis_flags & 0xFF0000FFU &
                 ~(kDepthSplatOutputsMask | kDepthSplatOutputMask | kDepthSplatInsetPassFlag)) |
                packed_frac |
                (1U << kDepthSplatOutputsShift) |
                (inset_pass ? kDepthSplatInsetPassFlag : 0U);
            list->SetComputeRootDescriptorTable(0,
                offset_gpu_handle(gpu_start, eye * kDescriptorBlockSize, descriptor_increment));
            list->SetComputeRootDescriptorTable(1,
                offset_gpu_handle(gpu_start, kSplatDescriptorBase + eye * kUavDescriptorCount,
                    descriptor_increment));
            list->SetComputeRoot32BitConstants(2, kSynthesisConstantCount, &parameters, 0);
        };
        list->SetPipelineState(depth_splat_clear_pipeline.Get());
        for (UINT eye = 0; eye < kMaxReprojectionViews; ++eye) {
            if (!built[eye]) continue;
            if (!eyes[eye].inset_only) {
                bind(eye, false);
                list->Dispatch((eyes[eye].columns + 7U) / 8U, (eyes[eye].rows + 7U) / 8U, 1);
            }
            if (eyes[eye].has_inset) {
                bind(eye, true);
                list->Dispatch((eyes[eye].inset_columns + 7U) / 8U, (eyes[eye].inset_rows + 7U) / 8U, 1);
            }
        }
        D3D12_RESOURCE_BARRIER cleared{};
        cleared.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        cleared.UAV.pResource = depth_splat.Get();
        list->ResourceBarrier(1, &cleared);
        list->SetPipelineState(depth_splat_build_pipeline.Get());
        for (UINT eye = 0; eye < kMaxReprojectionViews; ++eye) {
            if (!built[eye]) continue;
            if (!eyes[eye].inset_only) {
                bind(eye, false);
                list->Dispatch((eyes[eye].columns + 6U) / 8U, (eyes[eye].rows + 6U) / 8U, 1);
            }
            if (eyes[eye].has_inset) {
                bind(eye, true);
                list->Dispatch((eyes[eye].inset_columns + 6U) / 8U, (eyes[eye].inset_rows + 6U) / 8U, 1);
            }
            plan.flags[eye] = kDepthSplatFlag |
                (1U << kDepthSplatOutputsShift) |
                (eyes[eye].has_inset ? kDepthSplatInsetFlag : 0U);
            plan.active = true;
        }
        const std::array<D3D12_RESOURCE_BARRIER, 2> readable{
            transition_barrier(depth_splat.Get(),
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kShaderReadState),
            transition_barrier(graze_mask.Get(),
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kShaderReadState)};
        list->ResourceBarrier(static_cast<UINT>(readable.size()), readable.data());
        depth_splat_state = kShaderReadState;
        graze_mask_state = kShaderReadState;
        dred_marker(list, "OFXR depth splat complete");
        // 867, a synthesizer's first splat for an eye and whenever its grid
        // or its layout changes: a the eye << 48 | columns << 20 | rows,
        // b the synthetic outputs splatted, c the allocated slice count.
        for (UINT eye = 0; eye < kMaxReprojectionViews; ++eye) {
            if (!built[eye]) continue;
            const std::uint64_t a = (static_cast<std::uint64_t>(eye) << 48U) |
                (static_cast<std::uint64_t>(eyes[eye].columns & 0xFFFFFU) << 20U) |
                (eyes[eye].rows & 0xFFFFFU);
            const std::uint64_t key = (a << 10U) | (outputs << 6U) | depth_splat_slices;
            if (depth_splat_recorded[eye].exchange(key + 1U, std::memory_order_relaxed) == key + 1U) continue;
            bridge_flight_logger().event(BridgeFlightOperation::embedded_configuration, 867, a,
                outputs, depth_splat_slices);
        }
        return plan;
    }

    // 0.2 V546: the eye-order measurement (frame_synthesis.hlsl, MeasureEyeOrder)
    // for a swapchain of one eye whose guides carry the other stream's
    // evaluation (DlssMotionVectorSet::alternate), recorded on `list` with the
    // pair's sources and these guides' vectors readable. The verdict is copied
    // into the slot and reported once the slot's work has finished
    // (report_eye_order_verdict). True if it recorded: the caller restores its
    // pipeline.
    [[nodiscard]] bool record_eye_order(
        WorkSlot& slot, ID3D12GraphicsCommandList* list, const DlssMotionVectorSet& guides,
        const SynthesisParameters& draw_parameters,
        ID3D12Resource* previous_resource, ID3D12Resource* current_resource) noexcept {
        if (!eye_order_clear_pipeline || !eye_order_measure_pipeline || slot.eye_order_pending ||
            !guides.alternate || guides.eye_count != 1 || guides.resolved_eye < 0 ||
            guides.resolved_eye > 1 || !guides.eyes[0] || image_description.DepthOrArraySize != 1 ||
            previous_resource == nullptr || current_resource == nullptr) {
            return false;
        }
        const DlssMotionVectorFrame& guide = *guides.eyes[0];
        const DlssMotionVectorFrame& other = *guides.alternate;
        // The other stream is read through this one's rectangle and scale: the
        // same shape, or nothing to compare.
        if (guide.placed || other.placed || !guide.motion_vectors || !other.motion_vectors ||
            !same_device(device.Get(), guide.motion_vectors.Get()) ||
            !same_device(device.Get(), other.motion_vectors.Get()) ||
            guide.motion_x != other.motion_x || guide.motion_y != other.motion_y ||
            guide.motion_width != other.motion_width || guide.motion_height != other.motion_height ||
            guide.output_x != other.output_x || guide.output_y != other.output_y ||
            guide.output_width != other.output_width || guide.output_height != other.output_height ||
            guide.motion_width == 0 || guide.motion_height == 0) {
            return false;
        }
        const DXGI_FORMAT guide_format = motion_vector_view_format(guide.motion_vectors->GetDesc().Format);
        const DXGI_FORMAT other_format = motion_vector_view_format(other.motion_vectors->GetDesc().Format);
        if (guide_format == DXGI_FORMAT_UNKNOWN || other_format == DXGI_FORMAT_UNKNOWN) return false;
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = kEyeOrderVerdictBytes;
        buffer.Height = 1;
        buffer.DepthOrArraySize = 1;
        buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (!slot.eye_order_readback) {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_READBACK;
            heap.CreationNodeMask = 1;
            heap.VisibleNodeMask = 1;
            if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                    IID_PPV_ARGS(slot.eye_order_readback.ReleaseAndGetAddressOf())))) return false;
        }
        if (!eye_order_verdict) {
            const D3D12_HEAP_PROPERTIES heap = default_heap_properties(0);
            buffer.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                    IID_PPV_ARGS(eye_order_verdict.ReleaseAndGetAddressOf())))) return false;
            eye_order_verdict->SetName(L"OFXR Eye Order Verdict");
        }

        const D3D12_CPU_DESCRIPTOR_HANDLE cpu_start = slot.descriptor_heap->GetCPUDescriptorHandleForHeapStart();
        const D3D12_GPU_DESCRIPTOR_HANDLE gpu_start = slot.descriptor_heap->GetGPUDescriptorHandleForHeapStart();
        const UINT base = kEyeOrderDescriptorBase;
        D3D12_SHADER_RESOURCE_VIEW_DESC null_view{};
        null_view.Format = DXGI_FORMAT_R32_FLOAT;
        null_view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        null_view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        null_view.Texture2DArray.MipLevels = 1;
        null_view.Texture2DArray.ArraySize = 1;
        for (UINT index = 0; index < kSrvDescriptorCount; ++index) {
            device->CreateShaderResourceView(nullptr, &null_view,
                offset_cpu_handle(cpu_start, base + index, descriptor_increment));
        }
        // t0 and t1: the pair's sources.
        D3D12_SHADER_RESOURCE_VIEW_DESC source = null_view;
        source.Format = view_format;
        device->CreateShaderResourceView(previous_resource, &source,
            offset_cpu_handle(cpu_start, base, descriptor_increment));
        device->CreateShaderResourceView(current_resource, &source,
            offset_cpu_handle(cpu_start, base + 1U, descriptor_increment));
        // t6 this stream's vectors, t10 the other's.
        const auto vectors = [&](UINT index, const DlssMotionVectorFrame& frame, DXGI_FORMAT format) {
            D3D12_SHADER_RESOURCE_VIEW_DESC view = null_view;
            view.Format = format;
            view.Texture2DArray.FirstArraySlice =
                frame.motion_slice < frame.motion_vectors->GetDesc().DepthOrArraySize ? frame.motion_slice : 0U;
            device->CreateShaderResourceView(frame.motion_vectors.Get(), &view,
                offset_cpu_handle(cpu_start, base + index, descriptor_increment));
        };
        vectors(6U, guide, guide_format);
        vectors(10U, other, other_format);
        D3D12_UNORDERED_ACCESS_VIEW_DESC verdict{};
        verdict.Format = DXGI_FORMAT_R32_TYPELESS;
        verdict.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        verdict.Buffer.NumElements = kEyeOrderVerdictBytes / 4U;
        verdict.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device->CreateUnorderedAccessView(eye_order_verdict.Get(), nullptr, &verdict,
            offset_cpu_handle(cpu_start, base + kSrvDescriptorCount, descriptor_increment));
        D3D12_UNORDERED_ACCESS_VIEW_DESC null_target{};
        null_target.Format = DXGI_FORMAT_R32_FLOAT;
        null_target.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        for (UINT index = 1; index < kUavDescriptorCount; ++index) {
            device->CreateUnorderedAccessView(nullptr, nullptr, &null_target,
                offset_cpu_handle(cpu_start, base + kSrvDescriptorCount + index, descriptor_increment));
        }

        SynthesisParameters parameters = draw_parameters;
        apply_hybrid_guide_constants(parameters, guide);
        parameters.slice = 0;
        parameters.view_index = 0;
        const auto& rect = parameters.game_motion_rect;
        if (!(rect[2] >= 1.0F) || !(rect[3] >= 1.0F)) return false;
        const UINT columns = (guide.motion_width + 1U) / 2U;
        const UINT rows = (guide.motion_height + 1U) / 2U;

        dred_marker(list, "OFXR eye order begin");
        // The other stream's vectors readable for the pass; this stream's
        // already are.
        const bool other_moves = other.resource_state != kShaderReadState &&
            other.motion_vectors.Get() != guide.motion_vectors.Get();
        if (other_moves) {
            const auto to_read = transition_barrier(other.motion_vectors.Get(), other.resource_state, kShaderReadState);
            list->ResourceBarrier(1, &to_read);
        }
        ID3D12DescriptorHeap* heaps[] = {slot.descriptor_heap.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(root_signature.Get());
        list->SetComputeRootDescriptorTable(0, offset_gpu_handle(gpu_start, base, descriptor_increment));
        list->SetComputeRootDescriptorTable(1,
            offset_gpu_handle(gpu_start, base + kSrvDescriptorCount, descriptor_increment));
        list->SetComputeRoot32BitConstants(2, kSynthesisConstantCount, &parameters, 0);
        D3D12_RESOURCE_BARRIER written{};
        written.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        written.UAV.pResource = eye_order_verdict.Get();
        list->SetPipelineState(eye_order_clear_pipeline.Get());
        list->Dispatch(1, 1, 1);
        list->ResourceBarrier(1, &written);
        list->SetPipelineState(eye_order_measure_pipeline.Get());
        list->Dispatch((columns + 7U) / 8U, (rows + 7U) / 8U, 1);
        std::array<D3D12_RESOURCE_BARRIER, 2> after{};
        UINT after_count = 0;
        after[after_count++] = transition_barrier(eye_order_verdict.Get(),
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
        if (other_moves) {
            after[after_count++] = transition_barrier(
                other.motion_vectors.Get(), kShaderReadState, other.resource_state);
        }
        list->ResourceBarrier(after_count, after.data());
        list->CopyBufferRegion(slot.eye_order_readback.Get(), 0, eye_order_verdict.Get(), 0, kEyeOrderVerdictBytes);
        const auto back = transition_barrier(eye_order_verdict.Get(),
            D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        list->ResourceBarrier(1, &back);
        dred_marker(list, "OFXR eye order complete");
        slot.eye_order_pending = true;
        slot.eye_order_eye = static_cast<std::uint32_t>(guides.resolved_eye);
        slot.eye_order_assigned = guide.stream;
        slot.eye_order_alternate = other.stream;
        return true;
    }

    // The measurement for DLSS-G and FSR, which take the same guides as Hybrid
    // but compose elsewhere: their sources and vectors rest in their own states
    // until the provider's work, so they are made readable around the pass.
    void measure_eye_order(WorkSlot& slot, const RollingSource& previous_source,
        const RollingSource& current_source) noexcept {
        const auto& guides = current_source.motion_vectors;
        if (!guides || !guides->alternate || !guides->eyes[0] || !guides->eyes[0]->motion_vectors ||
            !previous_source.resource || !current_source.resource) return;
        ID3D12Resource* const previous = previous_source.resource.Get();
        ID3D12Resource* const current = current_source.resource.Get();
        const DlssMotionVectorFrame& guide = *guides->eyes[0];
        ID3D12GraphicsCommandList* const list = slot.command_list.Get();
        const bool vectors_move = guide.resource_state != kShaderReadState;
        std::array<D3D12_RESOURCE_BARRIER, 3> barriers{
            transition_barrier(previous, D3D12_RESOURCE_STATE_COMMON, kShaderReadState),
            transition_barrier(current, D3D12_RESOURCE_STATE_COMMON, kShaderReadState),
            transition_barrier(guide.motion_vectors.Get(), guide.resource_state, kShaderReadState)};
        list->ResourceBarrier(vectors_move ? 3U : 2U, barriers.data());
        SynthesisParameters parameters{};
        parameters.width = static_cast<UINT>(image_description.Width);
        parameters.height = image_description.Height;
        parameters.array_size = image_description.DepthOrArraySize;
        static_cast<void>(record_eye_order(slot, list, *guides, parameters, previous, current));
        barriers = {transition_barrier(previous, kShaderReadState, D3D12_RESOURCE_STATE_COMMON),
            transition_barrier(current, kShaderReadState, D3D12_RESOURCE_STATE_COMMON),
            transition_barrier(guide.motion_vectors.Get(), kShaderReadState, guide.resource_state)};
        list->ResourceBarrier(vectors_move ? 3U : 2U, barriers.data());
    }

    // The slot's eye-order verdict, once its work has finished, to the resolver.
    void report_eye_order_verdict(WorkSlot& slot) noexcept {
        if (!slot.eye_order_pending) return;
        slot.eye_order_pending = false;
        if (!slot.eye_order_readback) return;
        void* mapped = nullptr;
        const D3D12_RANGE read{0, kEyeOrderVerdictBytes};
        if (FAILED(slot.eye_order_readback->Map(0, &read, &mapped)) || mapped == nullptr) return;
        std::array<UINT, kEyeOrderVerdictBytes / 4U> words{};
        std::memcpy(words.data(), mapped, sizeof(words));
        const D3D12_RANGE none{0, 0};
        slot.eye_order_readback->Unmap(0, &none);
        xrfg::report_dlss_eye_order(slot.eye_order_eye, slot.eye_order_assigned,
            slot.eye_order_alternate, words[1], words[2], words[0]);
    }

    // 0.2 V559, V573: Hybrid's still mask (frame_synthesis.hlsl, BuildStillMask
    // and DilateStillMask) for every view of the pair, recorded on `list`
    // before the pair's draws, which find it at t10 of every block. The
    // guides' vectors are readable. The flags the draws carry: none with the
    // HUD fix off (nothing of it runs); kHudFixFlag alone where no mask could
    // be built, for the composition's per-pixel stroke test. The mask is kept
    // per image slice; the two views of a double-wide image each write their
    // own rectangle of it. The caller restores its pipeline if the mask's flag
    // comes back.
    [[nodiscard]] UINT record_still_mask(
        WorkSlot& slot, ID3D12GraphicsCommandList* list, const DlssMotionVectorSet& guides,
        const SynthesisParameters& draw_parameters,
        std::span<const D3D12ReprojectionView> target_views) noexcept {
        const UINT hud = hybrid_hud_fix_enabled() ? kHudFixFlag : 0U;
        if (hud == 0U) return 0U;
        // The harness compares the composition with and without it.
        if (GetEnvironmentVariableW(L"XRFG_DISABLE_STILL_MASK", nullptr, 0) != 0 ||
            !still_mask_build_pipeline || !still_mask_dilate_pipeline ||
            !still_mask_coarse_pipeline || !still_mask_global_pipeline ||
            target_views.empty() || target_views.size() > kMaxReprojectionViews ||
            image_description.DepthOrArraySize > kMaxReprojectionViews) {
            return hud;
        }
        if (still_mask_supported < 0) {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT support{};
            support.Format = DXGI_FORMAT_R8_UINT;
            still_mask_supported =
                SUCCEEDED(device->CheckFeatureSupport(
                    D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) &&
                (support.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) != 0 &&
                (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0 &&
                (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0
                    ? 1 : 0;
        }
        if (still_mask_supported == 0) return hud;
        // Each view reads its own eye's vectors.
        std::array<UINT, kMaxReprojectionViews> view_eyes{};
        for (UINT view_index = 0; view_index < static_cast<UINT>(target_views.size()); ++view_index) {
            const UINT slice = resolved_array_slice(target_views[view_index], view_index,
                target_views.size(), image_description.DepthOrArraySize);
            view_eyes[view_index] = hybrid_guide_eye(guides, view_index, slice, target_views.size());
            if (view_eyes[view_index] >= guides.eye_count || !guides.eyes[view_eyes[view_index]] ||
                !guides.eyes[view_eyes[view_index]]->motion_vectors) return hud;
        }
        const UINT width = (static_cast<UINT>(image_description.Width) + 1U) / 2U;
        const UINT height = (image_description.Height + 1U) / 2U;
        const UINT slices = kStillMaskSlicesPerImageSlice * image_description.DepthOrArraySize;
        if (width == 0 || height == 0) return hud;
        constexpr UINT kStillMaskMipLevels = 5U;
        const UINT padded_width = std::max(16U, (width + 15U) & ~15U);
        const UINT padded_height = std::max(16U, (height + 15U) & ~15U);
        if (!still_mask || still_mask_width < padded_width ||
            still_mask_height < padded_height || still_mask_slices < slices) {
            const D3D12_HEAP_PROPERTIES heap = default_heap_properties(0);
            D3D12_RESOURCE_DESC texture{};
            texture.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            texture.Width = std::max(padded_width, still_mask_width);
            texture.Height = std::max(padded_height, still_mask_height);
            texture.DepthOrArraySize = static_cast<UINT16>(std::max(slices, still_mask_slices));
            texture.MipLevels = kStillMaskMipLevels;
            texture.Format = DXGI_FORMAT_R8_UINT;
            texture.SampleDesc.Count = 1;
            texture.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            ComPtr<ID3D12Resource> mask;
            if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &texture,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(mask.GetAddressOf())))) {
                return hud;
            }
            mask->SetName(L"OFXR Still Mask");
            // A fresh texture is all zero: every age starts over.
            still_mask = std::move(mask);
            still_mask_width = static_cast<UINT>(texture.Width);
            still_mask_height = texture.Height;
            still_mask_slices = texture.DepthOrArraySize;
            still_mask_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }

        const D3D12_CPU_DESCRIPTOR_HANDLE cpu_start = slot.descriptor_heap->GetCPUDescriptorHandleForHeapStart();
        const D3D12_GPU_DESCRIPTOR_HANDLE gpu_start = slot.descriptor_heap->GetGPUDescriptorHandleForHeapStart();
        // The whole array and mip pyramid in every block: the draw reads Mip 0
        // and the coarse Mip-4 summary via the same t10 SRV.
        D3D12_SHADER_RESOURCE_VIEW_DESC array_view{};
        array_view.Format = DXGI_FORMAT_R8_UINT;
        array_view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        array_view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        array_view.Texture2DArray.MipLevels = kStillMaskMipLevels;
        array_view.Texture2DArray.ArraySize = still_mask_slices;
        for (UINT block = 0; block < kMaxReprojectionViews; ++block) {
            device->CreateShaderResourceView(still_mask.Get(), &array_view,
                offset_cpu_handle(cpu_start, block * kDescriptorBlockSize + 10U, descriptor_increment));
        }
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format = DXGI_FORMAT_R8_UINT;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        uav.Texture2DArray.ArraySize = still_mask_slices;
        uav.Texture2DArray.MipSlice = 0;
        device->CreateUnorderedAccessView(still_mask.Get(), nullptr, &uav,
            offset_cpu_handle(cpu_start, kStillMaskDescriptorBase, descriptor_increment));
        uav.Texture2DArray.MipSlice = 3;
        device->CreateUnorderedAccessView(still_mask.Get(), nullptr, &uav,
            offset_cpu_handle(cpu_start, kStillMaskDescriptorBase + 1U, descriptor_increment));
        uav.Texture2DArray.MipSlice = 4;
        device->CreateUnorderedAccessView(still_mask.Get(), nullptr, &uav,
            offset_cpu_handle(cpu_start, kStillMaskDescriptorBase + 2U, descriptor_increment));

        dred_marker(list, "OFXR still mask begin");
        if (still_mask_state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            const auto barrier = transition_barrier(still_mask.Get(),
                still_mask_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            list->ResourceBarrier(1, &barrier);
        }
        ID3D12DescriptorHeap* heaps[] = {slot.descriptor_heap.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(root_signature.Get());
        const UINT parity = still_mask_parity << kStillMaskParityShift;
        still_mask_parity ^= 1U;
        const UINT hud_strength = static_cast<UINT>(std::clamp(hybrid_hud_strength(), 0, 100));
        const UINT hud_margin = static_cast<UINT>(std::clamp(hybrid_hud_margin(), 0, 3));
        // StillMask compute passes do not read SynthesisFlags bits 8..23
        // (synthesis_fraction is only read in SynthesizeHybrid / DepthSplat).
        // Pack strength (bits 8..15), margin (bits 16..17), and valid bit (bit 18).
        const UINT hud_tuning_bits = ((hud_strength & 0xFFU) << 8U) |
            ((hud_margin & 0x3U) << 16U) | (1U << 18U);
        // Per view: its image slice and mapping, and its eye's block, whose
        // t6 holds the eye's vectors; the frames are at t0/t1 of every block.
        const auto bind = [&](UINT view_index) {
            SynthesisParameters parameters = draw_parameters;
            parameters.synthesis_flags =
                (parameters.synthesis_flags & ~0x00FFFF00U) | parity | hud_tuning_bits;
            parameters.slice = resolved_array_slice(target_views[view_index], view_index,
                target_views.size(), image_description.DepthOrArraySize);
            parameters.view_index = view_index;
            apply_hybrid_guide_constants(parameters, *guides.eyes[view_eyes[view_index]]);
            list->SetComputeRootDescriptorTable(0, offset_gpu_handle(gpu_start,
                view_eyes[view_index] * kDescriptorBlockSize, descriptor_increment));
            list->SetComputeRootDescriptorTable(1,
                offset_gpu_handle(gpu_start, kStillMaskDescriptorBase, descriptor_increment));
            list->SetComputeRoot32BitConstants(2, kSynthesisConstantCount, &parameters, 0);
        };
        list->SetPipelineState(still_mask_build_pipeline.Get());
        for (UINT view_index = 0; view_index < static_cast<UINT>(target_views.size()); ++view_index) {
            bind(view_index);
            const auto& rect = target_views[view_index].image_rect;
            const UINT rx0 = (rect.width > 0 ? rect.offset_x : 0U) / 2U;
            const UINT ry0 = (rect.height > 0 ? rect.offset_y : 0U) / 2U;
            const UINT rx1 = ((rect.width > 0 ? (rect.offset_x + rect.width) : static_cast<UINT>(image_description.Width)) + 1U) / 2U;
            const UINT ry1 = ((rect.height > 0 ? (rect.offset_y + rect.height) : image_description.Height) + 1U) / 2U;
            if (rx1 > rx0 && ry1 > ry0) {
                list->Dispatch((rx1 - rx0 + 7U) / 8U, (ry1 - ry0 + 7U) / 8U, 1);
            }
        }
        D3D12_RESOURCE_BARRIER built{};
        built.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        built.UAV.pResource = still_mask.Get();
        list->ResourceBarrier(1, &built);
        list->SetPipelineState(still_mask_dilate_pipeline.Get());
        UINT seen_slices = 0U;
        for (UINT view_index = 0; view_index < static_cast<UINT>(target_views.size()); ++view_index) {
            const UINT slice = resolved_array_slice(target_views[view_index], view_index,
                target_views.size(), image_description.DepthOrArraySize);
            if ((seen_slices & (1U << slice)) != 0U) continue;
            seen_slices |= (1U << slice);
            bind(view_index);
            list->Dispatch((width + 7U) / 8U, (height + 7U) / 8U, 1);
        }
        list->ResourceBarrier(1, &built);
        list->SetPipelineState(still_mask_coarse_pipeline.Get());
        const UINT m4_width = (width + 15U) / 16U;
        const UINT m4_height = (height + 15U) / 16U;
        seen_slices = 0U;
        for (UINT view_index = 0; view_index < static_cast<UINT>(target_views.size()); ++view_index) {
            const UINT slice = resolved_array_slice(target_views[view_index], view_index,
                target_views.size(), image_description.DepthOrArraySize);
            if ((seen_slices & (1U << slice)) != 0U) continue;
            seen_slices |= (1U << slice);
            bind(view_index);
            list->Dispatch((m4_width + 7U) / 8U, (m4_height + 7U) / 8U, 1);
        }
        list->ResourceBarrier(1, &built);
        list->SetPipelineState(still_mask_global_pipeline.Get());
        seen_slices = 0U;
        for (UINT view_index = 0; view_index < static_cast<UINT>(target_views.size()); ++view_index) {
            const UINT slice = resolved_array_slice(target_views[view_index], view_index,
                target_views.size(), image_description.DepthOrArraySize);
            if ((seen_slices & (1U << slice)) != 0U) continue;
            seen_slices |= (1U << slice);
            bind(view_index);
            list->Dispatch(1, 1, 1);
        }
        const auto readable = transition_barrier(still_mask.Get(),
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kShaderReadState);
        list->ResourceBarrier(1, &readable);
        still_mask_state = kShaderReadState;
        dred_marker(list, "OFXR still mask complete");
        // 861, once per synthesizer and whenever the mask's shape changes: a
        // width << 32 | height of the mask, b its slices.
        const std::uint64_t key = ((static_cast<std::uint64_t>(width) << 32U) | height) * 8U + slices;
        if (still_mask_recorded.exchange(key + 1U, std::memory_order_relaxed) != key + 1U) {
            bridge_flight_logger().event(BridgeFlightOperation::embedded_configuration, 861,
                (static_cast<std::uint64_t>(width) << 32U) | height, slices);
        }
        return hud | kStillMaskFlag;
    }

    [[nodiscard]] bool ensure_cursor_fix_slot_resources(WorkSlot& slot) noexcept {
        if (slot.cursor_coarse_grid && slot.cursor_blobs_buffer && slot.cursor_track_buffer) {
            return true;
        }
        const D3D12_HEAP_PROPERTIES heap = default_heap_properties(0);
        if (!slot.cursor_coarse_grid) {
            D3D12_RESOURCE_DESC grid_desc{};
            grid_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            grid_desc.Width = kCursorFixGridSize;
            grid_desc.Height = kCursorFixGridSize;
            grid_desc.DepthOrArraySize = 1;
            grid_desc.MipLevels = 1;
            grid_desc.Format = DXGI_FORMAT_R32_UINT;
            grid_desc.SampleDesc.Count = 1;
            grid_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &grid_desc,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                    IID_PPV_ARGS(slot.cursor_coarse_grid.ReleaseAndGetAddressOf())))) {
                return false;
            }
            slot.cursor_coarse_grid->SetName(L"OFXR Cursor Coarse Grid");
            slot.cursor_coarse_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
        auto make_uav_buffer = [&](UINT64 bytes, const wchar_t* name,
                                   ComPtr<ID3D12Resource>& out,
                                   D3D12_RESOURCE_STATES& state) -> bool {
            if (out) return true;
            D3D12_RESOURCE_DESC desc{};
            desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            desc.Width = bytes;
            desc.Height = 1;
            desc.DepthOrArraySize = 1;
            desc.MipLevels = 1;
            desc.Format = DXGI_FORMAT_UNKNOWN;
            desc.SampleDesc.Count = 1;
            desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
                    IID_PPV_ARGS(out.ReleaseAndGetAddressOf())))) {
                return false;
            }
            out->SetName(name);
            state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            return true;
        };
        if (!make_uav_buffer(kCursorFixBlobsBytes, L"OFXR Cursor Blobs",
                slot.cursor_blobs_buffer, slot.cursor_blobs_state)) {
            return false;
        }
        if (!make_uav_buffer(static_cast<UINT64>(kMaxReprojectionViews) * kCursorFixTrackStride,
                L"OFXR Cursor Tracks", slot.cursor_track_buffer, slot.cursor_track_state)) {
            return false;
        }
        if (!slot.cursor_track_readback) {
            D3D12_HEAP_PROPERTIES rb_heap{};
            rb_heap.Type = D3D12_HEAP_TYPE_READBACK;
            rb_heap.CreationNodeMask = 1;
            rb_heap.VisibleNodeMask = 1;
            D3D12_RESOURCE_DESC rb_desc{};
            rb_desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rb_desc.Width = static_cast<UINT64>(kMaxReprojectionViews) * kCursorFixTrackStride;
            rb_desc.Height = 1;
            rb_desc.DepthOrArraySize = 1;
            rb_desc.MipLevels = 1;
            rb_desc.Format = DXGI_FORMAT_UNKNOWN;
            rb_desc.SampleDesc.Count = 1;
            rb_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (SUCCEEDED(device->CreateCommittedResource(&rb_heap, D3D12_HEAP_FLAG_NONE, &rb_desc,
                    D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                    IID_PPV_ARGS(slot.cursor_track_readback.ReleaseAndGetAddressOf())))) {
                slot.cursor_track_readback->SetName(L"OFXR Cursor Track Readback");
                void* mapped = nullptr;
                if (SUCCEEDED(slot.cursor_track_readback->Map(0, nullptr, &mapped))) {
                    slot.cursor_track_readback_mapped = static_cast<const CursorTrackCpu*>(mapped);
                }
            }
        }
        return true;
    }

    [[nodiscard]] CursorFixConstants build_cursor_fix_constants(
        const SynthesisParameters& draw_parameters,
        const DlssMotionVectorFrame* guide,
        UINT view_index,
        UINT slice,
        UINT output,
        float fraction,
        const autonomous::MouseMotionSample& mouse,
        std::uint64_t now_ms) const noexcept {
        CursorFixConstants c{};
        c.width = draw_parameters.width;
        c.height = draw_parameters.height;
        c.slice = slice;
        c.eye_slot = std::min(view_index, kMaxReprojectionViews - 1U);
        const auto& m = draw_parameters.previous_mappings[c.eye_slot];
        c.target_rect = m.target_rect;
        c.source_rect = m.source_rect;
        c.target_tangents = m.target_tangents;
        c.source_tangents = m.source_tangents;
        c.target_to_source_rotation = m.target_to_source_rotation;
        const bool turned = output < synthetic_camera_turned.size() && synthetic_camera_turned[output];
        c.synthetic_to_current_rotation = turned
            ? synthetic_camera_rotations[output][c.eye_slot]
            : std::array<float, 4>{0.0F, 0.0F, 0.0F, 1.0F};
        if (turned) c.flags |= kCursorFixFlagSyntheticCamera;
        if (guide && usable_foveated_inset(*guide)) {
            c.flags |= kCursorFixFlagHasFoveatedInset;
            if (guide->foveated_inset_only) c.flags |= kCursorFixFlagFoveatedInsetOnly;
        }
        if (guide && !guide->foveated_inset_only && guide->motion_vectors) {
            c.flags |= kCursorFixFlagHasGameMotion;
            c.game_motion_rect = guide_motion_sample_rect(*guide);
            c.motion_output_rect = {
                static_cast<float>(guide->output_x),
                static_cast<float>(guide->output_y),
                static_cast<float>(guide->output_width),
                static_cast<float>(guide->output_height),
            };
            c.game_motion_scale = {
                guide->scale_x * static_cast<float>(guide->output_width) / c.game_motion_rect[2],
                guide->scale_y * static_cast<float>(guide->output_height) / c.game_motion_rect[3],
            };
            c.game_motion_jitter_delta = guide->jittered
                ? std::array<float, 2>{guide->jitter_x - guide->previous_jitter_x,
                                       guide->jitter_y - guide->previous_jitter_y}
                : std::array<float, 2>{};
        }
        if (mouse.has_delta) {
            c.flags |= kCursorFixFlagHasMouseDelta;
            c.mouse_delta = {mouse.dx, mouse.dy};
        }
        c.fraction = fraction;
        c.sensitivity = static_cast<float>(std::clamp(hybrid_mouse_cursor_sensitivity(), 0, 100)) * 0.01F;
        c.max_size_fraction = static_cast<float>(std::clamp(hybrid_mouse_cursor_max_size(), 1, 10)) * 0.01F;
        c.tolerance = static_cast<float>(std::clamp(hybrid_mouse_cursor_tolerance(), 0, 100)) * 0.01F;
        c.debug_flags = hybrid_mouse_cursor_debug() ? 1U : 0U;
        const std::uint64_t prev_ms = last_cursor_pos_ms[c.eye_slot];
        if (prev_ms != 0ULL && now_ms >= prev_ms && (now_ms - prev_ms) <= 500ULL) {
            c.prev_cursor_pos = last_cursor_pos[c.eye_slot];
            c.prev_cursor_weight = 1.0F;
        }
        c.stereo_hint_y = query_other_eye_stereo_y(this, c.eye_slot, now_ms);
        return c;
    }

    void flush_retired_cursor_readback(WorkSlot& slot, std::uint64_t now_ms) noexcept {
        if (!slot.cursor_track_readback_pending) return;
        slot.cursor_track_readback_pending = false;
        if (!slot.cursor_track_readback_mapped) return;
        for (UINT v = 0; v < kMaxReprojectionViews; ++v) {
            const CursorTrackCpu& tv = slot.cursor_track_readback_mapped[v];
            if (tv.valid != 0U && std::isfinite(tv.posB[0]) && std::isfinite(tv.posB[1])) {
                const float err = static_cast<float>((tv.diag_packed >> 8U) & 255U) / 255.0F;
                const float iou = static_cast<float>((tv.diag_packed >> 16U) & 255U) / 255.0F;
                const bool high_conf = (tv.mode == 1U)
                    ? (err < 0.22F && iou > 0.35F)
                    : (tv.confidence > 0.45F);
                if (high_conf) {
                    last_cursor_pos[v] = {tv.posB[0], tv.posB[1]};
                    last_cursor_pos_ms[v] = now_ms;
                    if (tv.mode == 1U && err < 0.18F && iou > 0.40F && slot.cursor_track_rect_h[v] > 1.0F) {
                        const float y_norm = (tv.posB[1] - slot.cursor_track_rect_y[v]) / slot.cursor_track_rect_h[v];
                        publish_stereo_cursor_y(this, v, y_norm, now_ms);
                    }
                }
            }
        }
        if (!bridge_flight_logger().enabled()) return;
        if (now_ms < last_cursor_diag_log_ms + 80ULL) return;
        last_cursor_diag_log_ms = now_ms;
        const CursorTrackCpu& t = slot.cursor_track_readback_mapped[0];
        auto clamp_u16 = [](float v) -> std::uint64_t {
            if (!std::isfinite(v) || v <= 0.0F) return 0ULL;
            return static_cast<std::uint64_t>(std::min(v, 65535.0F));
        };
        auto clamp_i16_u = [](float v) -> std::uint64_t {
            if (!std::isfinite(v)) return 0ULL;
            const int iv = std::clamp(static_cast<int>(std::lround(v)), -32768, 32767);
            return static_cast<std::uint16_t>(static_cast<std::int16_t>(iv));
        };
        const std::uint64_t a =
            (static_cast<std::uint64_t>(t.valid & 1U)) |
            (static_cast<std::uint64_t>(t.mode & 7U) << 1U) |
            (static_cast<std::uint64_t>(t.blob_count & 63U) << 4U) |
            (static_cast<std::uint64_t>(t.diag_packed) << 16U);
        const std::uint64_t b =
            (clamp_u16(t.posA_B[0]) << 48U) |
            (clamp_u16(t.posA_B[1]) << 32U) |
            (clamp_u16(t.posB[0]) << 16U) |
            clamp_u16(t.posB[1]);
        const std::uint64_t c =
            (clamp_u16(t.half_extent[0]) << 48U) |
            (clamp_u16(t.half_extent[1]) << 32U) |
            (clamp_i16_u(slot.cursor_track_readback_dx) << 16U) |
            clamp_i16_u(slot.cursor_track_readback_dy);
        bridge_flight_logger().event(BridgeFlightOperation::embedded_configuration, 873, a, b, c);
    }

    // Hybrid mouse cursor fix (Stage 0-2): runs ONLY when enabled AND mouse
    // movement was observed within the recent activity window (~200 ms).
    // Returns true when tracking was recorded into slot.cursor_track_buffer
    // (left in kShaderReadState for Stage 3 apply quads).
    [[nodiscard]] bool record_cursor_track(
        WorkSlot& slot,
        ID3D12GraphicsCommandList* list,
        const DlssMotionVectorSet& guides,
        const SynthesisParameters& draw_parameters,
        std::span<const D3D12ReprojectionView> target_views,
        ID3D12Resource* previous_resource,
        ID3D12Resource* current_resource,
        autonomous::MouseMotionSample& out_mouse) noexcept {
        out_mouse = {};
        const std::uint64_t now_ms = GetTickCount64();
        flush_retired_cursor_readback(slot, now_ms);
        if (!hybrid_mouse_cursor_fix_enabled() ||
            (draw_parameters.synthesis_flags & 1U) != 0U ||
            !previous_resource || !current_resource ||
            target_views.empty() || target_views.size() > kMaxReprojectionViews) {
            return false;
        }
        // Fallback OS cursor delta poll when raw input hooks are not firing.
        POINT pt{};
        if (GetCursorPos(&pt)) {
            if (has_last_os_cursor_pos &&
                (pt.x != last_os_cursor_pos.x || pt.y != last_os_cursor_pos.y)) {
                autonomous::note_mouse_motion(
                    static_cast<float>(pt.x - last_os_cursor_pos.x),
                    static_cast<float>(pt.y - last_os_cursor_pos.y),
                    false);
            }
            last_os_cursor_pos = pt;
            has_last_os_cursor_pos = true;
        }
        out_mouse = autonomous::sample_mouse_motion(now_ms);
        if (!out_mouse.active) {
            last_cursor_pos_ms = {};
            clear_stereo_cursor_owner(this);
            if (cursor_fix_logged_active) {
                cursor_fix_logged_active = false;
                bridge_flight_logger().event(BridgeFlightOperation::embedded_configuration, 873,
                    0x100000000ULL | 2U);
            }
            return false;
        }
        if (!ensure_cursor_fix_pipelines()) return false;
        if (!ensure_cursor_fix_slot_resources(slot)) return false;

        if (!cursor_fix_logged_active) {
            cursor_fix_logged_active = true;
            bridge_flight_logger().event(BridgeFlightOperation::embedded_configuration, 873,
                0x100000000ULL | 3U, out_mouse.has_delta ? 1U : 0U);
        }

        const D3D12_CPU_DESCRIPTOR_HANDLE cpu_start =
            slot.descriptor_heap->GetCPUDescriptorHandleForHeapStart();
        const D3D12_GPU_DESCRIPTOR_HANDLE gpu_start =
            slot.descriptor_heap->GetGPUDescriptorHandleForHeapStart();

        D3D12_SHADER_RESOURCE_VIEW_DESC color_srv{};
        color_srv.Format = view_format;
        color_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        color_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        color_srv.Texture2DArray.MipLevels = 1;
        color_srv.Texture2DArray.ArraySize = image_description.DepthOrArraySize;

        D3D12_SHADER_RESOURCE_VIEW_DESC grid_srv{};
        grid_srv.Format = DXGI_FORMAT_R32_UINT;
        grid_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        grid_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        grid_srv.Texture2D.MipLevels = 1;

        D3D12_SHADER_RESOURCE_VIEW_DESC blobs_srv{};
        blobs_srv.Format = DXGI_FORMAT_R32_TYPELESS;
        blobs_srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        blobs_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        blobs_srv.Buffer.NumElements = kCursorFixBlobsBytes / 4U;
        blobs_srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;

        D3D12_SHADER_RESOURCE_VIEW_DESC track_srv{};
        track_srv.Format = DXGI_FORMAT_UNKNOWN;
        track_srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        track_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        track_srv.Buffer.NumElements = kMaxReprojectionViews;
        track_srv.Buffer.StructureByteStride = kCursorFixTrackStride;

        D3D12_UNORDERED_ACCESS_VIEW_DESC grid_uav{};
        grid_uav.Format = DXGI_FORMAT_R32_UINT;
        grid_uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;

        D3D12_UNORDERED_ACCESS_VIEW_DESC blobs_uav{};
        blobs_uav.Format = DXGI_FORMAT_R32_TYPELESS;
        blobs_uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        blobs_uav.Buffer.NumElements = kCursorFixBlobsBytes / 4U;
        blobs_uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;

        D3D12_UNORDERED_ACCESS_VIEW_DESC track_uav{};
        track_uav.Format = DXGI_FORMAT_UNKNOWN;
        track_uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        track_uav.Buffer.NumElements = kMaxReprojectionViews;
        track_uav.Buffer.StructureByteStride = kCursorFixTrackStride;

        dred_marker(list, "OFXR cursor fix track begin");
        if (slot.cursor_track_state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            const auto b = transition_barrier(slot.cursor_track_buffer.Get(),
                slot.cursor_track_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            list->ResourceBarrier(1, &b);
            slot.cursor_track_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }

        ID3D12DescriptorHeap* heaps[] = {slot.descriptor_heap.Get()};
        list->SetDescriptorHeaps(1, heaps);
        list->SetComputeRootSignature(cursor_fix_root_signature.Get());

        for (UINT view_index = 0; view_index < static_cast<UINT>(target_views.size()); ++view_index) {
            const UINT slice = resolved_array_slice(target_views[view_index], view_index,
                target_views.size(), image_description.DepthOrArraySize);
            const UINT eye = hybrid_guide_eye(guides, view_index, slice, target_views.size());
            const DlssMotionVectorFrame* view_guide =
                (eye < guides.eye_count && guides.eyes[eye]) ? guides.eyes[eye].get() : nullptr;

            const UINT block_base = kCursorFixDescriptorBase + view_index * kCursorFixBlockSize;
            device->CreateShaderResourceView(previous_resource, &color_srv,
                offset_cpu_handle(cpu_start, block_base + 0U, descriptor_increment));
            device->CreateShaderResourceView(current_resource, &color_srv,
                offset_cpu_handle(cpu_start, block_base + 1U, descriptor_increment));

            D3D12_SHADER_RESOURCE_VIEW_DESC mv_srv{};
            mv_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            mv_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            mv_srv.Texture2DArray.MipLevels = 1;
            mv_srv.Texture2DArray.ArraySize = 1;
            if (view_guide && !view_guide->foveated_inset_only && view_guide->motion_vectors) {
                const auto mv_desc = view_guide->motion_vectors->GetDesc();
                mv_srv.Format = motion_vector_view_format(mv_desc.Format);
                mv_srv.Texture2DArray.FirstArraySlice = view_guide->motion_slice;
                device->CreateShaderResourceView(view_guide->motion_vectors.Get(), &mv_srv,
                    offset_cpu_handle(cpu_start, block_base + 2U, descriptor_increment));
            } else {
                mv_srv.Format = DXGI_FORMAT_R16G16_FLOAT;
                device->CreateShaderResourceView(nullptr, &mv_srv,
                    offset_cpu_handle(cpu_start, block_base + 2U, descriptor_increment));
            }
            device->CreateShaderResourceView(slot.cursor_coarse_grid.Get(), &grid_srv,
                offset_cpu_handle(cpu_start, block_base + 3U, descriptor_increment));
            device->CreateShaderResourceView(slot.cursor_blobs_buffer.Get(), &blobs_srv,
                offset_cpu_handle(cpu_start, block_base + 4U, descriptor_increment));
            device->CreateShaderResourceView(slot.cursor_track_buffer.Get(), &track_srv,
                offset_cpu_handle(cpu_start, block_base + 5U, descriptor_increment));

            D3D12_SHADER_RESOURCE_VIEW_DESC region_srv{};
            region_srv.Format = DXGI_FORMAT_R32_TYPELESS;
            region_srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            region_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            region_srv.Buffer.FirstElement = static_cast<UINT64>(eye) * kDepthRegionFloatsPerEye;
            region_srv.Buffer.NumElements = kDepthRegionFloatsPerEye;
            region_srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
            device->CreateShaderResourceView(
                (slot.depth_regions && eye < kMaxReprojectionViews) ? slot.depth_regions.Get() : nullptr,
                &region_srv,
                offset_cpu_handle(cpu_start, block_base + 6U, descriptor_increment));

            D3D12_SHADER_RESOURCE_VIEW_DESC inset_mv_srv{};
            inset_mv_srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            inset_mv_srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            inset_mv_srv.Texture2DArray.MipLevels = 1;
            inset_mv_srv.Texture2DArray.ArraySize = 1;
            if (view_guide && usable_foveated_inset(*view_guide)) {
                const auto& inset = *view_guide->foveated_inset;
                const auto imv_desc = inset.motion_vectors->GetDesc();
                inset_mv_srv.Format = motion_vector_view_format(imv_desc.Format);
                inset_mv_srv.Texture2DArray.FirstArraySlice = inset.motion_slice;
                device->CreateShaderResourceView(inset.motion_vectors.Get(), &inset_mv_srv,
                    offset_cpu_handle(cpu_start, block_base + 7U, descriptor_increment));
            } else {
                inset_mv_srv.Format = DXGI_FORMAT_R16G16_FLOAT;
                device->CreateShaderResourceView(nullptr, &inset_mv_srv,
                    offset_cpu_handle(cpu_start, block_base + 7U, descriptor_increment));
            }

            device->CreateUnorderedAccessView(slot.cursor_coarse_grid.Get(), nullptr, &grid_uav,
                offset_cpu_handle(cpu_start, block_base + kCursorFixSrvCount + 0U, descriptor_increment));
            device->CreateUnorderedAccessView(slot.cursor_blobs_buffer.Get(), nullptr, &blobs_uav,
                offset_cpu_handle(cpu_start, block_base + kCursorFixSrvCount + 1U, descriptor_increment));
            device->CreateUnorderedAccessView(slot.cursor_track_buffer.Get(), nullptr, &track_uav,
                offset_cpu_handle(cpu_start, block_base + kCursorFixSrvCount + 2U, descriptor_increment));

            std::array<D3D12_RESOURCE_BARRIER, 2> pre_detect{};
            UINT pre_count = 0;
            if (slot.cursor_coarse_state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                pre_detect[pre_count++] = transition_barrier(slot.cursor_coarse_grid.Get(),
                    slot.cursor_coarse_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                slot.cursor_coarse_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
            if (slot.cursor_blobs_state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
                pre_detect[pre_count++] = transition_barrier(slot.cursor_blobs_buffer.Get(),
                    slot.cursor_blobs_state, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                slot.cursor_blobs_state = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
            }
            if (pre_count > 0) list->ResourceBarrier(pre_count, pre_detect.data());

            const CursorFixConstants constants = build_cursor_fix_constants(
                draw_parameters, view_guide, view_index, slice, 0U, 0.5F, out_mouse, now_ms);
            slot.cursor_track_rect_y[constants.eye_slot] = constants.target_rect[1];
            slot.cursor_track_rect_h[constants.eye_slot] = constants.target_rect[3];
            list->SetComputeRootDescriptorTable(0,
                offset_gpu_handle(gpu_start, block_base, descriptor_increment));
            list->SetComputeRootDescriptorTable(1,
                offset_gpu_handle(gpu_start, block_base + kCursorFixSrvCount, descriptor_increment));
            list->SetComputeRoot32BitConstants(2, kCursorFixConstantCount, &constants, 0);

            const UINT groups = (kCursorFixGridSize + 7U) / 8U;
            list->SetPipelineState(cursor_fix_detect_pipeline.Get());
            list->Dispatch(groups, groups, 1);

            std::array<D3D12_RESOURCE_BARRIER, 2> post_detect{};
            post_detect[0] = transition_barrier(slot.cursor_coarse_grid.Get(),
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kShaderReadState);
            slot.cursor_coarse_state = kShaderReadState;
            post_detect[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            post_detect[1].UAV.pResource = slot.cursor_blobs_buffer.Get();
            list->ResourceBarrier(2, post_detect.data());

            list->SetPipelineState(cursor_fix_blobs_pipeline.Get());
            list->Dispatch(groups, groups, 1);

            const auto post_blobs = transition_barrier(slot.cursor_blobs_buffer.Get(),
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kShaderReadState);
            slot.cursor_blobs_state = kShaderReadState;
            list->ResourceBarrier(1, &post_blobs);

            list->SetPipelineState(cursor_fix_match_pipeline.Get());
            list->Dispatch(1, 1, 1);
        }

        if (slot.cursor_track_readback && slot.cursor_track_readback_mapped) {
            const auto to_copy = transition_barrier(slot.cursor_track_buffer.Get(),
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->ResourceBarrier(1, &to_copy);
            list->CopyResource(slot.cursor_track_readback.Get(), slot.cursor_track_buffer.Get());
            const auto to_read = transition_barrier(slot.cursor_track_buffer.Get(),
                D3D12_RESOURCE_STATE_COPY_SOURCE, kShaderReadState);
            list->ResourceBarrier(1, &to_read);
            slot.cursor_track_state = kShaderReadState;
            slot.cursor_track_readback_pending = true;
            slot.cursor_track_readback_dx = out_mouse.dx;
            slot.cursor_track_readback_dy = out_mouse.dy;
        } else {
            const auto track_readable = transition_barrier(slot.cursor_track_buffer.Get(),
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kShaderReadState);
            slot.cursor_track_state = kShaderReadState;
            list->ResourceBarrier(1, &track_readable);
        }
        dred_marker(list, "OFXR cursor fix track complete");
        return true;
    }

    // Hybrid mouse cursor fix (Stage 3): erase Frame-A/B cursor ghosts and
    // composite the smoothly interpolated cursor on top of the bound synthetic RTV.
    void record_cursor_apply(
        WorkSlot& slot,
        ID3D12GraphicsCommandList* draw_commands,
        ID3D12PipelineState*& active_pipeline,
        const SynthesisParameters& draw_parameters,
        const DlssMotionVectorFrame* view_guide,
        const D3D12ReprojectionView& target_view,
        UINT view_index,
        UINT slice,
        UINT output,
        const autonomous::MouseMotionSample& mouse) const noexcept {
        if (!cursor_fix_root_signature || !cursor_fix_apply_pipeline) return;
        const D3D12_GPU_DESCRIPTOR_HANDLE gpu_start =
            slot.descriptor_heap->GetGPUDescriptorHandleForHeapStart();
        const UINT block_base = kCursorFixDescriptorBase + view_index * kCursorFixBlockSize;
        const UINT tex_w = static_cast<UINT>(image_description.Width);
        const UINT tex_h = image_description.Height;
        const D3D12ImageRect eye = resolved_rect(target_view.image_rect, tex_w, tex_h);
        const D3D12_RECT eye_scissor{
            static_cast<LONG>(eye.offset_x),
            static_cast<LONG>(eye.offset_y),
            static_cast<LONG>(eye.offset_x + eye.width),
            static_cast<LONG>(eye.offset_y + eye.height),
        };
        const CursorFixConstants constants = build_cursor_fix_constants(
            draw_parameters, view_guide, view_index, slice, output,
            synthetic_output_fraction(output), mouse, 0ULL);

        draw_commands->SetGraphicsRootSignature(cursor_fix_root_signature.Get());
        draw_commands->SetPipelineState(cursor_fix_apply_pipeline.Get());
        active_pipeline = nullptr;
        draw_commands->RSSetScissorRects(1, &eye_scissor);
        draw_commands->SetGraphicsRootDescriptorTable(0,
            offset_gpu_handle(gpu_start, block_base, descriptor_increment));
        draw_commands->SetGraphicsRoot32BitConstants(2, kCursorFixConstantCount, &constants, 0);
        const UINT vertex_count = (constants.debug_flags & 1U) != 0U ? (4U + 32U) * 6U : 18U;
        draw_commands->DrawInstanced(vertex_count, 1, 0, 0);

        // Restore Hybrid graphics root signature & default tables for the next view/output.
        draw_commands->SetGraphicsRootSignature(root_signature.Get());
        draw_commands->SetGraphicsRootDescriptorTable(0, gpu_start);
        draw_commands->SetGraphicsRootDescriptorTable(1,
            offset_gpu_handle(gpu_start, kSrvDescriptorCount, descriptor_increment));
    }

    // NOTE: the synthetic destination is drawn into while the private
    // swapchains rest in COMMON, which is not a state D3D12 promotes to
    // RENDER_TARGET implicitly - it promotes into the copy and shader-read
    // states, not that one. Bracketing the draws with an explicit
    // COMMON -> RENDER_TARGET -> COMMON pair is correct by the spec and was
    // tried in V148: it cost about a third of the frame rate and made frame
    // times erratic, which is what a barrier through COMMON does to a large
    // render target - a full decompress, and on this path a serialisation
    // against the other queue that gives back the overlap the private queue
    // exists to win.
    //
    // So the draws are left as they are. This is undefined behaviour that
    // NVIDIA tolerates, and the whole dedicated-queue path is NVIDIA-only by
    // decision, but it is undefined behaviour and it is written down here
    // rather than discovered again. The way out is not a cheaper barrier: it
    // is to stop writing runtime-owned images from the private queue at all,
    // compositing into layer-owned intermediates that can carry
    // ALLOW_SIMULTANEOUS_ACCESS and copying across on the application's
    // queue - which is what the D3D11 interop path already does.

    static constexpr std::uint64_t kGuidePredecessorMismatch = 16;

    [[nodiscard]] std::uint64_t game_motion_pair_failure_code(
        const RollingSource& previous_source,
        const RollingSource& current_source,
        UINT expected_eye_count) const noexcept {
        const auto& previous_vectors = previous_source.motion_vectors;
        const auto& current = current_source.motion_vectors;
        if (!previous_vectors) return 1;
        if (!current) return 2;
        if (previous_vectors->eye_count == 0) return 3;
        if (previous_vectors->eye_count != current->eye_count) return 4;
        if (current->eye_count != expected_eye_count) return 5;
        if (current->eye_count > kDlssMotionVectorEyeCount) return 6;
        for (UINT eye = 0; eye < current->eye_count; ++eye) {
            const auto& a = previous_vectors->eyes[eye];
            const auto& b = current->eyes[eye];
            if (!a) return 10 + 100 * eye;
            if (!b) return 11 + 100 * eye;
            if (b->reset) return 12 + 100 * eye;
            if (a->stream != b->stream) return 13 + 100 * eye;
            if (a->epoch != b->epoch) return 14 + 100 * eye;
            if (a->serial == 0) return 15 + 100 * eye;
            if (b->previous_serial != a->serial) return kGuidePredecessorMismatch + 100 * eye;
            if (b->serial <= a->serial) return 17 + 100 * eye;
            if (!b->motion_vectors) return 18 + 100 * eye;
            if (!b->producer_queue) return 19 + 100 * eye;
            if (!compatible_game_motion_resource(
                    *b, b->motion_vectors.Get()))
                return 20 + 100 * eye;
            if (b->foveated_inset_only &&
                (!nvidia_options.hybrid || !usable_foveated_inset(*b)))
                return 21 + 100 * eye;
        }
        return 0;
    }

    [[nodiscard]] bool valid_game_motion_pair(
        const RollingSource& previous_source,
        const RollingSource& current_source,
        UINT expected_eye_count) const noexcept {
        return game_motion_pair_failure_code(
            previous_source, current_source, expected_eye_count) == 0;
    }

    // The current source carries the previous source's guide set unchanged:
    // same stream, epoch and serial for every eye (UEVR AFW's warped frame).
    [[nodiscard]] static bool game_guides_reused(
        const RollingSource& previous_source,
        const RollingSource& current_source) noexcept {
        const auto& previous_vectors = previous_source.motion_vectors;
        const auto& current = current_source.motion_vectors;
        if (!previous_vectors || !current || current->eye_count == 0 ||
            previous_vectors->eye_count != current->eye_count) return false;
        for (UINT eye = 0; eye < std::min<UINT>(current->eye_count, kDlssMotionVectorEyeCount); ++eye) {
            const auto& a = previous_vectors->eyes[eye];
            const auto& b = current->eyes[eye];
            if (!a || !b || a->stream != b->stream || a->epoch != b->epoch ||
                a->serial == 0 || b->serial != a->serial) return false;
        }
        return true;
    }

    [[nodiscard]] static std::uint64_t first_guide_serial(const RollingSource& source) noexcept {
        return source.motion_vectors && source.motion_vectors->eye_count != 0 &&
            source.motion_vectors->eyes[0] ? source.motion_vectors->eyes[0]->serial : 0;
    }

    HalfRateGuideCadence guide_cadence; // record_pair (synthesis worker) only

    [[nodiscard]] bool has_complete_game_motion_set(
        const RollingSource& source) const noexcept {
        const auto& frames = source.motion_vectors;
        // Packed stereo has two viewports in one texture slice. Match the
        // same eye domain used by record_fsr_pair and can_pair_fsr, so a valid
        // packed guide set can prime instead of being rejected indefinitely.
        const UINT expected_guide_eyes = std::min<UINT>(
            std::max<UINT>(image_description.DepthOrArraySize, source.view_count),
            kDlssMotionVectorEyeCount);
        if (!frames || frames->eye_count == 0 ||
            frames->eye_count != expected_guide_eyes ||
            frames->eye_count > kDlssMotionVectorEyeCount) {
            return false;
        }
        for (UINT eye = 0; eye < frames->eye_count; ++eye) {
            const auto& frame = frames->eyes[eye];
            if (!frame || frame->stream == 0 || frame->epoch == 0 ||
                frame->serial == 0) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] HRESULT wait_aer_guide_dependencies(
        const RollingSource& first,const RollingSource& second,
        const DlssMotionVectorSet* composer=nullptr,bool validate_only=false,
        std::vector<std::pair<ComPtr<ID3D12Fence>,std::uint64_t>>* deferred_waits=nullptr) noexcept {
        const bool rife_guided = rife && (rife_anti_shimmer_mode()>=2 || hybrid_hud_fix_enabled());
        if(!nvidia_options.ofr ||
            (generation_mode==D3D12FrameGenerationMode::ofxr && !nvidia_options.hybrid && !rife_guided))return S_OK;
        // Resolving a token may enqueue guide readiness on the ingress queue
        // AFTER its colour capture was signalled. The isolated synthesis lane
        // must consume the guide receipts directly; the earlier colour fence
        // alone does not cover those later waits. No CPU wait or queue-tail
        // fence is introduced. Composer bridge vectors own their receipts too.
        std::array<std::pair<ID3D12Fence*,std::uint64_t>,18> waits{};
        UINT count=0;
        for(const auto* set:{first.motion_vectors.get(),second.motion_vectors.get(),composer}) {
            if(!set)continue;
            for(UINT eye=0;eye<std::min(set->eye_count,kDlssMotionVectorEyeCount);++eye) {
                const auto& frame=set->eyes[eye];if(!frame)continue;
                for(const auto* input:{frame.get(),frame->bridge.get(),frame->foveated_inset.get()}) {
                    if(!input || input->producer_queue.Get()==queue.Get())continue;
                    if(!input->producer_fence || !input->producer_fence_value)return DXGI_ERROR_WAS_STILL_DRAWING;
                    auto found=std::find_if(waits.begin(),waits.begin()+count,[&](const auto& entry) {
                        return entry.first==input->producer_fence.Get();
                    });
                    if(found!=waits.begin()+count)found->second=std::max(found->second,input->producer_fence_value);
                    else waits[count++]={input->producer_fence.Get(),input->producer_fence_value};
                }
            }
        }
        if(validate_only)return S_OK;
        if(deferred_waits!=nullptr) {
            try {
                deferred_waits->clear();
                deferred_waits->reserve(count);
                for(UINT i=0;i<count;++i)deferred_waits->emplace_back(waits[i].first,waits[i].second);
            } catch(...) {return E_OUTOFMEMORY;}
            return S_OK;
        }
        for(UINT i=0;i<count;++i) {
            const HRESULT result=queue->Wait(waits[i].first,waits[i].second);
            if(FAILED(result))return result;
        }
        return S_OK;
    }

    [[nodiscard]] HRESULT place_aer_source_guides(RollingSource& source) noexcept {
        const bool rife_guided = rife && (rife_anti_shimmer_mode()>=2 || hybrid_hud_fix_enabled());
        if(!nvidia_options.ofr ||
            (generation_mode==D3D12FrameGenerationMode::ofxr && !nvidia_options.hybrid && !rife_guided) ||
            !source.motion_vectors)return S_OK;
        const auto extent=source.motion_vectors->uevr_aer_image_extent;
        if(extent[0] || extent[1]) {
            if(source.view_count!=1 || extent[0]!=image_description.Width || extent[1]!=image_description.Height)
                return kD3D12FrameSynthesisStaleGuides;
            const auto& v=source.views[0];const auto r=resolved_rect(v.image_rect,extent[0],extent[1]);
            const DlssEyeView view{0,0,0,0,int(r.offset_x),int(r.offset_y),r.width,r.height};
            auto placed=place_uevr_aer_guides(source.motion_vectors,extent[0],extent[1],view,v.logical_eye);
            if(!placed)return kD3D12FrameSynthesisStaleGuides;
            source.motion_vectors=std::move(placed);return S_OK;
        }
        if(!allow_luke_guide_device_alias)return S_OK;
        std::array<DlssEyeView,kDlssMotionVectorEyeCount> views{};
        if(source.view_count>views.size())return kD3D12FrameSynthesisStaleGuides;
        for(UINT i=0;i<source.view_count;++i) {
            const auto& v=source.views[i];const auto& f=v.fov;
            const auto r=resolved_rect(v.image_rect,UINT(image_description.Width),image_description.Height);
            views[i]={std::tan(f.angle_left),std::tan(f.angle_right),std::tan(f.angle_up),
                std::tan(f.angle_down),int(r.offset_x),int(r.offset_y),r.width,r.height};
        }
        auto placed=place_luke_aer_guides(source.motion_vectors,{views.data(),source.view_count});
        if(!placed) {
            static std::atomic<unsigned> placement_misses{0};
            if (bridge_flight_logger().enabled() && placement_misses.fetch_add(1, std::memory_order_relaxed) < 16U) {
                const auto pack_tangents = [](float l, float r, float u, float d) noexcept -> std::uint64_t {
                    const auto field = [](float value) noexcept -> std::uint64_t {
                        const float scaled = std::clamp(value * 4096.0F, -32768.0F, 32767.0F);
                        return static_cast<std::uint64_t>(static_cast<std::uint16_t>(
                            static_cast<std::int16_t>(std::isfinite(scaled) ? scaled : 0.0F)));
                    };
                    return field(l) | (field(r) << 16U) | (field(u) << 32U) | (field(d) << 48U);
                };
                for (UINT i = 0; i < source.view_count && i < source.motion_vectors->eye_count; ++i) {
                    const auto& f = source.motion_vectors->eyes[i];
                    const auto& v = views[i];
                    const DlssViewGeometry g = f ? dlss_view_geometry(*f, DlssViewAxes::physical) : DlssViewGeometry{};
                    bridge_flight_logger().event(BridgeFlightOperation::luke_afw_stage,
                        g.known ? static_cast<std::int64_t>(i) : -1, 1493,
                        pack_tangents(v.tan_left, v.tan_right, v.tan_up, v.tan_down),
                        g.known ? pack_tangents(g.tan_left, g.tan_right, g.tan_up, g.tan_down) : 0ULL);
                    bridge_flight_logger().event(BridgeFlightOperation::luke_afw_stage,
                        static_cast<std::int64_t>(i), 1494,
                        f ? ((static_cast<std::uint64_t>(f->output_width) << 32U) | f->output_height) : 0ULL,
                        (static_cast<std::uint64_t>(v.width) << 32U) | v.height);
                }
            }
            return kD3D12FrameSynthesisStaleGuides;
        }
        source.motion_vectors=std::move(placed);
        return S_OK;
    }

    void synthetic_target_state(ID3D12GraphicsCommandList* list,
                                std::uint32_t index, bool rendering) {
        if (release_state == D3D12_RESOURCE_STATE_RENDER_TARGET) return;
        const auto barrier = transition_barrier(synthetic_destinations[index].resource.Get(),
            rendering ? release_state : D3D12_RESOURCE_STATE_RENDER_TARGET,
            rendering ? D3D12_RESOURCE_STATE_RENDER_TARGET : release_state);
        list->ResourceBarrier(1, &barrier);
    }

    [[nodiscard]] bool unchanged_game_motion_pair(
        const RollingSource& previous_source,
        const RollingSource& current_source,
        UINT expected_eye_count) const noexcept {
        const auto& previous_vectors = previous_source.motion_vectors;
        const auto& current = current_source.motion_vectors;
        if (!previous_vectors || !current || previous_vectors->eye_count == 0 ||
            previous_vectors->eye_count != current->eye_count ||
            current->eye_count != expected_eye_count ||
            current->eye_count > kDlssMotionVectorEyeCount) {
            return false;
        }
        for (UINT eye = 0; eye < current->eye_count; ++eye) {
            const auto& a = previous_vectors->eyes[eye];
            const auto& b = current->eyes[eye];
            if (!a || !b || a->reset || b->reset || a->stream != b->stream ||
                a->epoch != b->epoch || a->serial == 0 ||
                a->serial != b->serial ||
                a->previous_serial != b->previous_serial) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] HRESULT record_game_motion_pair(
        WorkSlot& slot,
        const RollingSource& previous_source,
        const RollingSource& current_source,
        std::span<const D3D12ReprojectionView> target_views,
        std::uint32_t synthetic_destination_index,
        std::uint32_t current_destination_index,
        const std::optional<OverlayPlacement>& debug_marker) noexcept {
        const auto& guides = current_source.motion_vectors;
        if (!guides || !valid_game_motion_pair(
                previous_source, current_source,
                std::min<UINT>(std::max<UINT>(image_description.DepthOrArraySize,
                    current_source.view_count), kDlssMotionVectorEyeCount))) {
            return E_INVALIDARG;
        }
        dred_marker(slot.command_list.Get(), "OFXR DLSS-vector begin");
        ID3D12Resource* const previous_resource = previous_source.resource.Get();
        ID3D12Resource* const current_resource = current_source.resource.Get();
        ID3D12Resource* const current_destination =
            current_destinations.empty() ? nullptr
                : current_destinations[current_destination_index].resource.Get();
        ID3D12Resource* const synthetic_destination =
            synthetic_destinations[synthetic_destination_index].resource.Get();
        for (UINT eye = 0; eye < guides->eye_count; ++eye) {
            ID3D12Resource* const motion_resource = guides->eyes[eye]->motion_vectors.Get();
            if (motion_resource == previous_resource || motion_resource == current_resource ||
                (current_destination != nullptr && motion_resource == current_destination) ||
                motion_resource == synthetic_destination) {
                return E_INVALIDARG;
            }
        }
        for (UINT view_index = 0; view_index < target_views.size(); ++view_index) {
            const UINT slice = resolved_array_slice(target_views[view_index], view_index,
                target_views.size(), image_description.DepthOrArraySize);
            if (slice >= guides->eye_count) return E_INVALIDARG;
            const UINT guide_eye = image_description.DepthOrArraySize == 1 && guides->eye_count == target_views.size()
                ? view_index : slice;
            const auto& guide = guides->eyes[guide_eye];
            const D3D12ImageRect rect = resolved_rect(
                target_views[view_index].image_rect,
                static_cast<UINT>(image_description.Width), image_description.Height);
            const std::uint64_t rect_right =
                static_cast<std::uint64_t>(rect.offset_x) + rect.width;
            const std::uint64_t rect_bottom =
                static_cast<std::uint64_t>(rect.offset_y) + rect.height;
            const std::uint64_t guide_right =
                static_cast<std::uint64_t>(guide->output_x) + guide->output_width;
            const std::uint64_t guide_bottom =
                static_cast<std::uint64_t>(guide->output_y) + guide->output_height;
            if (rect.width == 0 || rect.height == 0 ||
                rect.offset_x < guide->output_x || rect.offset_y < guide->output_y ||
                rect_right > guide_right || rect_bottom > guide_bottom) {
                return E_INVALIDARG;
            }
        }
        create_source_views(slot, previous_resource, current_resource,
            DXGI_FORMAT_UNKNOWN, guides->eye_count);
        HRESULT result = create_game_motion_views(slot, *guides, std::min<UINT>(
            std::max<UINT>(image_description.DepthOrArraySize, current_source.view_count),
            kDlssMotionVectorEyeCount),
            std::span<const D3D12ReprojectionView>(current_source.views.data(), current_source.view_count));
        if (FAILED(result)) return result;
        // NVIDIA work slots also own a second command list. This route bypasses
        // OFA, but the list was reset with the slot and must still be closed
        // before the slot can be reused on a later frame.
        if (slot.synthesis_command_list) {
            result = slot.synthesis_command_list->Close();
            if (FAILED(result)) return result;
        }

        std::array<D3D12_RESOURCE_BARRIER, 4> before{};
        UINT before_count = 0;
        before[before_count++] = transition_barrier(previous_resource,
            D3D12_RESOURCE_STATE_COMMON, kShaderReadState);
        before[before_count++] = transition_barrier(current_resource,
            D3D12_RESOURCE_STATE_COMMON, kShaderReadState);
        for (UINT eye = 0; eye < guides->eye_count; ++eye) {
            const auto& guide = guides->eyes[eye];
            if (guide->resource_state != kShaderReadState &&
                (eye == 0 || guide->motion_vectors.Get() !=
                                 guides->eyes[0]->motion_vectors.Get())) {
                before[before_count++] = transition_barrier(guide->motion_vectors.Get(),
                    guide->resource_state, kShaderReadState);
            }
        }
        slot.command_list->ResourceBarrier(before_count, before.data());

        ID3D12DescriptorHeap* heaps[] = {slot.descriptor_heap.Get()};
        slot.command_list->SetDescriptorHeaps(1, heaps);
        slot.command_list->SetGraphicsRootSignature(root_signature.Get());
        const auto gpu_start = slot.descriptor_heap->GetGPUDescriptorHandleForHeapStart();
        slot.command_list->SetPipelineState(game_motion_graphics_pipeline.Get());
        dred_marker(slot.command_list.Get(), "OFXR DLSS-vector compose");
        slot.command_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        SynthesisParameters parameters{};
        parameters.synthesis_flags = packed_synthesis_fraction(synthetic_fraction);
        parameters.width = static_cast<UINT>(image_description.Width);
        parameters.height = image_description.Height;
        parameters.array_size = image_description.DepthOrArraySize;
        parameters.flow_block_size = 1;
        parameters.use_game_motion = 1;
        // A against B's own camera: the synthetic's, where it has one of its
        // own, is applied per draw.
        for (UINT view_index = 0; view_index < target_views.size(); ++view_index) {
            parameters.previous_mappings[view_index] = make_camera_mapping(
                previous_source.views[view_index], current_source.views[view_index],
                static_cast<UINT>(image_description.Width), image_description.Height);
        }
        const auto view_mappings = parameters.previous_mappings;

        const auto rtv_start = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        for (UINT output = 0; output < synthetic_output_count(); ++output) {
            const UINT output_destination = synthetic_output_destination(output, synthetic_destination_index);
            parameters.synthesis_flags = (parameters.synthesis_flags & 0xFFU) |
                packed_synthesis_fraction(synthetic_output_fraction(output));
            const UINT first_rtv = output_destination * image_description.DepthOrArraySize;
            synthetic_target_state(slot.command_list.Get(), output_destination, true);
            for (UINT view_index = 0; view_index < target_views.size(); ++view_index) {
                const UINT slice = resolved_array_slice(target_views[view_index], view_index,
                    target_views.size(), image_description.DepthOrArraySize);
                if (slice >= guides->eye_count) return E_INVALIDARG;
                const UINT guide_eye = image_description.DepthOrArraySize == 1 && guides->eye_count == target_views.size()
                    ? view_index : slice;
                const auto& guide = guides->eyes[guide_eye];
                const UINT descriptor_base = guide_eye * kDescriptorBlockSize;
                slot.command_list->SetGraphicsRootDescriptorTable(0,
                    offset_gpu_handle(gpu_start, descriptor_base, descriptor_increment));
                slot.command_list->SetGraphicsRootDescriptorTable(1,
                    offset_gpu_handle(gpu_start, descriptor_base + kSrvDescriptorCount,
                        descriptor_increment));
                parameters.slice = slice;
                parameters.view_index = view_index;
                // The optical-flow fields are unused by the game-motion branch.
                // Reuse them to carry the DLSS output rectangle associated with
                // the stable eye stream without growing the root constants.
                parameters.flow_width = guide->output_x;
                parameters.flow_height = guide->output_y;
                parameters.flow_block_size = guide->output_width;
                parameters.game_motion_padding = guide->output_height;
                // A guide placed by its camera (MSFS 2024's foveated
                // periphery) maps the fractional part of its vectors under
                // the image rectangle, so the scale into image pixels is the
                // camera's.
                parameters.game_motion_rect = guide_motion_sample_rect(*guide);
                // DLSS low-resolution vectors are expressed in render-space pixel
                // units after applying MV_Scale. Synthesis and pose reprojection
                // operate in the final output rectangle's pixel space, so convert
                // both vector components into that same coordinate system.
                parameters.game_motion_scale = {
                    guide->scale_x * static_cast<float>(guide->output_width) /
                        parameters.game_motion_rect[2],
                    guide->scale_y * static_cast<float>(guide->output_height) /
                        parameters.game_motion_rect[3]};
                parameters.game_motion_jitter_delta = guide->jittered
                    ? std::array<float, 2>{
                          guide->jitter_x - guide->previous_jitter_x,
                          guide->jitter_y - guide->previous_jitter_y}
                    : std::array<float, 2>{};
                parameters.previous_mappings = view_mappings;
                apply_synthetic_camera(parameters, output, view_index);
                slot.command_list->SetGraphicsRoot32BitConstants(2,
                    kSynthesisConstantCount, &parameters, 0);
                const auto rtv = offset_cpu_handle(rtv_start, first_rtv + slice, rtv_increment);
                slot.command_list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
                set_viewport_and_scissor(slot.command_list.Get(), target_views[view_index].image_rect,
                    static_cast<UINT>(image_description.Width), image_description.Height);
                slot.command_list->DrawInstanced(3, 1, 0, 0);
                clear_synthetic_marker(slot.command_list.Get(), rtv, target_views[view_index],
                    static_cast<UINT>(image_description.Width), image_description.Height, debug_marker);
            }
            synthetic_target_state(slot.command_list.Get(), output_destination, false);
        }

        std::array<D3D12_RESOURCE_BARRIER, 5> after{};
        UINT after_count = 0;
        after[after_count++] = transition_barrier(previous_resource,
            kShaderReadState, D3D12_RESOURCE_STATE_COMMON);
        after[after_count++] = transition_barrier(current_resource,
            kShaderReadState,
            current_destination != nullptr ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_COMMON);
        if (current_destination != nullptr) {
            after[after_count++] = transition_barrier(current_destination,
                release_state, D3D12_RESOURCE_STATE_COPY_DEST);
        }
        for (UINT eye = 0; eye < guides->eye_count; ++eye) {
            const auto& guide = guides->eyes[eye];
            if (guide->resource_state != kShaderReadState &&
                (eye == 0 || guide->motion_vectors.Get() !=
                                 guides->eyes[0]->motion_vectors.Get())) {
                after[after_count++] = transition_barrier(guide->motion_vectors.Get(),
                    kShaderReadState, guide->resource_state);
            }
        }
        slot.command_list->ResourceBarrier(after_count, after.data());
        if (current_destination != nullptr) {
            dred_marker(slot.command_list.Get(), "OFXR DLSS-vector current copy");
            slot.command_list->CopyResource(current_destination, current_resource);
            const std::array<D3D12_RESOURCE_BARRIER, 2> finish{
                transition_barrier(current_resource, D3D12_RESOURCE_STATE_COPY_SOURCE,
                    D3D12_RESOURCE_STATE_COMMON),
                transition_barrier(current_destination, D3D12_RESOURCE_STATE_COPY_DEST,
                    release_state)};
            slot.command_list->ResourceBarrier(static_cast<UINT>(finish.size()), finish.data());
        }
        dred_marker(slot.command_list.Get(), "OFXR DLSS-vector complete");
        return S_OK;
    }

    [[nodiscard]] HRESULT record_cinema_color(
        WorkSlot& slot, const RollingSource& source,
        std::span<const D3D12ReprojectionView> views) noexcept {
        // One shared scratch array is safe: all writes and FSR reads are on
        // the same synthesis queue, in submission order. It is never resized
        // or destroyed independently of the synthesizer's existing lifetime.
        const DXGI_FORMAT format = linear_color_view_format(view_format, view_format);
        if (!cinema_flat_color) {
            auto desc = image_description;
            desc.Format = format;
            desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            const auto properties = default_heap_properties(0);
            HRESULT hr = device->CreateCommittedResource(&properties,
                D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                nullptr, IID_PPV_ARGS(cinema_flat_color.GetAddressOf()));
            if (FAILED(hr)) return hr;
            cinema_flat_color->SetName(L"OFXR Cinema final-colour pullback");
        }
        if (!cinema_flat_rtv_heap) {
            D3D12_DESCRIPTOR_HEAP_DESC heap{};
            heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            heap.NumDescriptors = image_description.DepthOrArraySize;
            const HRESULT hr = device->CreateDescriptorHeap(&heap,
                IID_PPV_ARGS(cinema_flat_rtv_heap.GetAddressOf()));
            if (FAILED(hr)) return hr;
            for (UINT slice = 0; slice < heap.NumDescriptors; ++slice) {
                D3D12_RENDER_TARGET_VIEW_DESC rtv{};
                rtv.Format = format;
                rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
                rtv.Texture2DArray.FirstArraySlice = slice;
                rtv.Texture2DArray.ArraySize = 1;
                device->CreateRenderTargetView(cinema_flat_color.Get(), &rtv,
                    offset_cpu_handle(cinema_flat_rtv_heap->GetCPUDescriptorHandleForHeapStart(), slice, rtv_increment));
            }
        }
        if (!slot.cinema_source_heap) {
            D3D12_DESCRIPTOR_HEAP_DESC heap{};
            heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            heap.NumDescriptors = 1;
            heap.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            const HRESULT hr = device->CreateDescriptorHeap(&heap,
                IID_PPV_ARGS(slot.cinema_source_heap.GetAddressOf()));
            if (FAILED(hr)) return hr;
        }
        // Validate every eye before recording the first transition.
        for (UINT eye = 0; eye < views.size(); ++eye) {
            const UINT slice = resolved_array_slice(views[eye], eye, views.size(), image_description.DepthOrArraySize);
            if (slice >= source.motion_vectors->eye_count || !source.motion_vectors->eyes[slice]) return E_INVALIDARG;
            const auto& guide = *source.motion_vectors->eyes[slice];
            const D3D12ImageRect rect{guide.output_x, guide.output_y, guide.output_width, guide.output_height};
            if (rect.width == 0 || rect.height == 0 ||
                !rect_within_resource(rect, static_cast<UINT>(image_description.Width), image_description.Height)) return E_INVALIDARG;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = view_format;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2DArray.MipLevels = 1;
        srv.Texture2DArray.ArraySize = image_description.DepthOrArraySize;
        device->CreateShaderResourceView(source.resource.Get(), &srv,
            slot.cinema_source_heap->GetCPUDescriptorHandleForHeapStart());
        const std::array<D3D12_RESOURCE_BARRIER, 2> before{
            transition_barrier(source.resource.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            transition_barrier(cinema_flat_color.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET)};
        slot.command_list->ResourceBarrier(2, before.data());
        ID3D12DescriptorHeap* heaps[]{slot.cinema_source_heap.Get()};
        slot.command_list->SetDescriptorHeaps(1, heaps);
        slot.command_list->SetGraphicsRootSignature(fsr_cinema_root_signature.Get());
        slot.command_list->SetPipelineState(cinema_flatten_pipeline.Get());
        slot.command_list->SetGraphicsRootDescriptorTable(0, slot.cinema_source_heap->GetGPUDescriptorHandleForHeapStart());
        slot.command_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        for (UINT eye = 0; eye < views.size(); ++eye) {
            const UINT slice = resolved_array_slice(views[eye], eye, views.size(), image_description.DepthOrArraySize);
            const auto& guide = *source.motion_vectors->eyes[slice];
            const D3D12ImageRect rect{guide.output_x, guide.output_y, guide.output_width, guide.output_height};
            const auto rtv = offset_cpu_handle(cinema_flat_rtv_heap->GetCPUDescriptorHandleForHeapStart(), slice, rtv_increment);
            const float black[]{0, 0, 0, 1};
            slot.command_list->ClearRenderTargetView(rtv, black, 0, nullptr);
            slot.command_list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            set_viewport_and_scissor(slot.command_list.Get(), rect,
                static_cast<UINT>(image_description.Width), image_description.Height);
            FsrCinemaPanelParameters parameters{};
            parameters.clip_positions = source.presentation_transform.clip_positions[eye];
            parameters.source_slice = slice;
            slot.command_list->SetGraphicsRoot32BitConstants(1, kFsrCinemaPanelConstantCount, &parameters, 0);
            slot.command_list->DrawInstanced(3, 1, 0, 0);
        }
        const std::array<D3D12_RESOURCE_BARRIER, 2> after{
            transition_barrier(source.resource.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
            transition_barrier(cinema_flat_color.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON)};
        slot.command_list->ResourceBarrier(2, after.data());
        return S_OK;
    }

    [[nodiscard]] HRESULT record_fsr_pair(
        WorkSlot& slot,
        const RollingSource& previous_source,
        const RollingSource& current_source,
        std::span<const D3D12ReprojectionView> target_views,
        std::uint32_t synthetic_destination_index,
        std::uint32_t current_destination_index,
        const std::optional<OverlayPlacement>& debug_marker) noexcept {
        const auto& guides = current_source.motion_vectors;
        const bool cinema_projection =
            current_source.presentation_transform.active;
        const std::uint32_t fsr_domain = cinema_projection ? 1U : 0U;
        auto& fsr_frame_generator = fsr_frame_generators[fsr_domain];
        if (!fsr_frame_generator || target_views.empty() ||
            target_views.size() != current_source.view_count ||
            target_views.size() != previous_source.view_count) {
            return E_INVALIDARG;
        }
        if (!guides) {
            report_fsr_frame_generation_status(
                FsrFrameGenerationStatus::waiting_for_guides);
            if (has_complete_game_motion_set(previous_source)) {
                // The alternating-eye matcher deliberately returns no pair on
                // the odd publication between two complete Ghost stereo sets.
                // Pass this AFW frame through without discarding the last
                // complete source; the next even publication can pair with it.
                bridge_flight_logger().event(
                    BridgeFlightOperation::fsr_recovery,
                    kD3D12FrameSynthesisStaleGuides,
                    5,
                    previous_source.motion_vectors->eyes[0]->serial,
                    current_source.ticket.serial);
                return kD3D12FrameSynthesisStaleGuides;
            }
            const auto previous_serial = previous_source.motion_vectors &&
                    previous_source.motion_vectors->eye_count != 0 &&
                    previous_source.motion_vectors->eyes[0]
                ? previous_source.motion_vectors->eyes[0]->serial
                : 0;
            bridge_flight_logger().event(
                BridgeFlightOperation::fsr_recovery,
                DXGI_ERROR_WAS_STILL_DRAWING,
                6,
                previous_serial,
                current_source.ticket.serial);
            return DXGI_ERROR_WAS_STILL_DRAWING;
        }
        const UINT expected_guide_eyes = std::min<UINT>(
            std::max<UINT>(image_description.DepthOrArraySize,
                           current_source.view_count),
            kDlssMotionVectorEyeCount);
        if (unchanged_game_motion_pair(
                previous_source, current_source, expected_guide_eyes)) {
            report_fsr_frame_generation_status(
                FsrFrameGenerationStatus::waiting_for_guides);
            bridge_flight_logger().event(
                BridgeFlightOperation::fsr_recovery,
                kD3D12FrameSynthesisStaleGuides,
                4,
                guides->eyes[0]->serial,
                current_source.ticket.serial);
            return kD3D12FrameSynthesisStaleGuides;
        }
        const std::uint64_t guide_failure =
            game_motion_pair_failure_code(
                previous_source, current_source, expected_guide_eyes);
        if (guide_failure != 0) {
            report_fsr_frame_generation_status(
                FsrFrameGenerationStatus::waiting_for_guides);
            // A skipped DLSS publication leaves no motion for this interval.
            // Discard the pair and let the worker prime both eyes again.
            const HRESULT refusal = guide_failure % 100 == kGuidePredecessorMismatch
                ? kD3D12FrameSynthesisStaleGuides
                : DXGI_ERROR_WAS_STILL_DRAWING;
            const auto previous_serial = previous_source.motion_vectors &&
                    previous_source.motion_vectors->eye_count != 0 &&
                    previous_source.motion_vectors->eyes[0]
                ? previous_source.motion_vectors->eyes[0]->serial
                : 0;
            const auto current_serial = current_source.motion_vectors &&
                    current_source.motion_vectors->eye_count != 0 &&
                    current_source.motion_vectors->eyes[0]
                ? current_source.motion_vectors->eyes[0]->serial
                : 0;
            bridge_flight_logger().event(
                BridgeFlightOperation::fsr_recovery,
                refusal,
                100 + guide_failure,
                previous_serial,
                current_serial);
            return refusal;
        }
        if (cinema_projection &&
            (current_source.presentation_transform.view_count !=
                 target_views.size() ||
             fsr_cinema_root_signature == nullptr ||
             fsr_cinema_panel_pipeline == nullptr)) {
            return E_INVALIDARG;
        }

        // The V1571 Witcher renderer snapshots this exact XR colour before
        // its late HUD draw. The normal VR image and snapshot share format,
        // extent, eye slices and transfer domain. Cinema requires its own
        // panel-space pullback and deliberately stays on the prior FSR path.
        slot.hudless_source.Reset();
        bool hudless_pair_ready = false;
        const auto display_time = current_source.views[0].display_time;
        if (!cinema_projection && display_time != 0) {
            if (auto* const get_hudless = witcher_hudless_color_export()) {
                ID3D12Resource* borrowed{};
                if (get_hudless(display_time, &borrowed) != 0 &&
                    borrowed != nullptr) {
                    slot.hudless_source.Attach(borrowed);
                    const auto hudless_description = borrowed->GetDesc();
                    hudless_pair_ready = same_device(device.Get(), borrowed) &&
                        hudless_description.Dimension ==
                            D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
                        hudless_description.Width == image_description.Width &&
                        hudless_description.Height == image_description.Height &&
                        hudless_description.DepthOrArraySize ==
                            image_description.DepthOrArraySize &&
                        linear_color_view_format(
                            hudless_description.Format, DXGI_FORMAT_UNKNOWN) ==
                            linear_color_view_format(
                                image_description.Format, DXGI_FORMAT_UNKNOWN);
                }
            }
        }
        if (hudless_pair_ready) {
            for (UINT view_index = 0; view_index < target_views.size(); ++view_index) {
                if (current_source.views[view_index].display_time != display_time)
                    hudless_pair_ready = false;
            }
        }

        std::array<D3D12FsrEyeInput, kMaxReprojectionViews> inputs{};
        const bool witcher_cinema = cinema_projection &&
            witcher_hudless_color_export() != nullptr;
        if (witcher_cinema) {
            const HRESULT flatten_result = record_cinema_color(slot, current_source, target_views);
            if (FAILED(flatten_result)) return flatten_result;
        }
        std::array<D3D12ReprojectionView, kMaxReprojectionViews> midpoint_views{};
        const bool log_fsr_eyes = bridge_flight_logger().enabled() &&
            ((fsr_eye_diagnostic_pair++ % 120U) == 0U);
        for (UINT view_index = 0; view_index < target_views.size(); ++view_index) {
            const UINT resource_slice = resolved_array_slice(
                target_views[view_index], view_index, target_views.size(),
                image_description.DepthOrArraySize);
            const UINT guide_eye = resolved_fsr_guide_eye(
                target_views[view_index], view_index, target_views.size(),
                image_description.DepthOrArraySize, guides->eye_count);
            if (resource_slice >= image_description.DepthOrArraySize ||
                guide_eye >= guides->eye_count || !guides->eyes[guide_eye]) {
                report_fsr_frame_generation_status(
                    FsrFrameGenerationStatus::waiting_for_guides);
                bridge_flight_logger().event(
                    BridgeFlightOperation::fsr_recovery,
                    DXGI_ERROR_WAS_STILL_DRAWING,
                    201 + view_index,
                    resource_slice,
                    guides->eye_count);
                return DXGI_ERROR_WAS_STILL_DRAWING;
            }
            const auto& guide = *guides->eyes[guide_eye];
            if (!guide.depth || !guide.motion_vectors ||
                !compatible_game_motion_resource(
                    guide, guide.depth.Get()) ||
                !compatible_game_motion_resource(
                    guide, guide.motion_vectors.Get())) {
                report_fsr_frame_generation_status(
                    FsrFrameGenerationStatus::waiting_for_guides);
                const std::uint64_t resource_failure = !guide.depth
                    ? 220
                    : !guide.motion_vectors
                        ? 221
                        : !compatible_game_motion_resource(
                              guide, guide.depth.Get())
                            ? 222
                            : 223;
                bridge_flight_logger().event(
                    BridgeFlightOperation::fsr_recovery,
                    DXGI_ERROR_WAS_STILL_DRAWING,
                    resource_failure,
                    guide.serial,
                    view_index);
                return DXGI_ERROR_WAS_STILL_DRAWING;
            }
            // FSR's colour/optical-flow/temporal input is scene only. The
            // final HUD-containing image is read solely by the later output
            // compositor, after FSR has finished its synthesis.
            ID3D12Resource* color_resource = hudless_pair_ready
                ? slot.hudless_source.Get() : current_source.resource.Get();
            UINT color_slice = resource_slice;
            D3D12ImageRect color_rect = resolved_rect(
                current_source.views[view_index].image_rect,
                static_cast<UINT>(image_description.Width),
                image_description.Height);
            if (witcher_cinema) {
                color_resource = cinema_flat_color.Get();
                color_slice = resource_slice;
                color_rect = {
                    guide.output_x, guide.output_y,
                    guide.output_width, guide.output_height};
            } else if (cinema_projection) {
                if (!guide.output ||
                    !compatible_game_motion_resource(
                        guide, guide.output.Get()) ||
                    guide.output_width == 0 || guide.output_height == 0) {
                    report_fsr_frame_generation_status(
                        FsrFrameGenerationStatus::waiting_for_guides);
                    return DXGI_ERROR_WAS_STILL_DRAWING;
                }
                const auto output_description = guide.output->GetDesc();
                if (output_description.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
                    guide.output_slice >= output_description.DepthOrArraySize ||
                    guide.output_x + guide.output_width > output_description.Width ||
                    guide.output_y + guide.output_height > output_description.Height) {
                    return E_INVALIDARG;
                }
                color_resource = guide.output.Get();
                color_slice = guide.output_slice;
                color_rect = {guide.output_x, guide.output_y,
                              guide.output_width, guide.output_height};
            }
            D3D12ImageRect depth_rect{
                guide.depth_x, guide.depth_y,
                guide.depth_width, guide.depth_height};
            D3D12ImageRect motion_rect{
                guide.motion_x, guide.motion_y,
                guide.motion_width, guide.motion_height};
            if (guide.placed) {
                const auto regions = allow_luke_guide_device_alias && nvidia_options.ofr
                    ? fsr_luke_aer_guide_regions(guide) : fsr_guide_regions(guide);
                if (!regions) return kD3D12FrameSynthesisStaleGuides;
                depth_rect = {regions->depth[0], regions->depth[1], regions->depth[2], regions->depth[3]};
                motion_rect = {regions->motion[0], regions->motion[1], regions->motion[2], regions->motion[3]};
            }
            if (allow_luke_guide_device_alias && !cinema_projection && !guide.placed) {
                // Luke's final AER eye is 3063x3344 while the pre-AER DLSS
                // depth and motion guides are square. FSR assumes render and
                // display rectangles describe the same aspect ratio. Crop the
                // guides around their optical center so the post-AER colour
                // and its guides share one projection domain.
                depth_rect = centered_aspect_rect(depth_rect, color_rect);
                motion_rect = centered_aspect_rect(motion_rect, color_rect);
            }
            inputs[view_index] = {
                color_resource,
                color_slice,
                resource_slice,
                color_rect,
                guide.depth.Get(),
                depth_rect,
                guide.depth_resource_state,
                guide.motion_vectors.Get(),
                motion_rect,
                guide.resource_state,
                guide.scale_x,
                guide.scale_y,
                guide.jitter_x,
                guide.jitter_y,
                guide.frame_time_delta_ms,
                guide.camera_near,
                guide.camera_far,
                guide.camera_data_valid && !guide.placed
                    ? guide.camera_fov_vertical
                    : std::abs(current_source.views[view_index].fov.angle_up -
                               current_source.views[view_index].fov.angle_down),
                current_source.views[view_index].pose,
                {guide.camera_position[0], guide.camera_position[1],
                 guide.camera_position[2]},
                {guide.camera_up[0], guide.camera_up[1], guide.camera_up[2]},
                {guide.camera_right[0], guide.camera_right[1],
                 guide.camera_right[2]},
                {guide.camera_forward[0], guide.camera_forward[1],
                 guide.camera_forward[2]},
                guide.depth_inverted,
                guide.depth_infinite,
                guide.jittered,
                guide.reset,
                guide.camera_data_valid,
            };
            inputs[view_index].motion_slice = guide.motion_slice;
            inputs[view_index].guide_stream=guide.stream;inputs[view_index].guide_epoch=guide.epoch;
            inputs[view_index].guide_serial=guide.serial;inputs[view_index].guide_previous_serial=guide.previous_serial;
            midpoint_views[view_index] = current_source.views[view_index];
            midpoint_views[view_index].image_rect = color_rect;
            midpoint_views[view_index].pose = interpolate_pose(
                previous_source.views[view_index].pose,
                current_source.views[view_index].pose, 0.5F);
            midpoint_views[view_index].fov = {
                std::lerp(previous_source.views[view_index].fov.angle_left,
                          current_source.views[view_index].fov.angle_left, 0.5F),
                std::lerp(previous_source.views[view_index].fov.angle_right,
                          current_source.views[view_index].fov.angle_right, 0.5F),
                std::lerp(previous_source.views[view_index].fov.angle_up,
                          current_source.views[view_index].fov.angle_up, 0.5F),
                std::lerp(previous_source.views[view_index].fov.angle_down,
                          current_source.views[view_index].fov.angle_down, 0.5F),
            };

            if (log_fsr_eyes) {
                const auto color_description = color_resource->GetDesc();
                const auto depth_description = guide.depth->GetDesc();
                const auto motion_description = guide.motion_vectors->GetDesc();
                const std::uint64_t slices_and_arrays =
                    (static_cast<std::uint64_t>(resource_slice) & 0xffULL) |
                    ((static_cast<std::uint64_t>(color_slice) & 0xffULL) << 8U) |
                    ((static_cast<std::uint64_t>(inputs[view_index].output_slice) & 0xffULL) << 16U) |
                    ((static_cast<std::uint64_t>(guide.motion_slice) & 0xffULL) << 24U) |
                    ((static_cast<std::uint64_t>(color_description.DepthOrArraySize) & 0xffULL) << 32U) |
                    ((static_cast<std::uint64_t>(depth_description.DepthOrArraySize) & 0xffULL) << 40U) |
                    ((static_cast<std::uint64_t>(motion_description.DepthOrArraySize) & 0xffULL) << 48U) |
                    (static_cast<std::uint64_t>(guide.reset ? 1U : 0U) << 56U);
                bridge_flight_logger().event(
                    BridgeFlightOperation::fsr_eye_binding,
                    static_cast<std::int64_t>(view_index),
                    guide.stream,
                    guide.serial,
                    slices_and_arrays);
                bridge_flight_logger().event(
                    BridgeFlightOperation::fsr_eye_resources,
                    static_cast<std::int64_t>(view_index),
                    reinterpret_cast<std::uintptr_t>(color_resource),
                    reinterpret_cast<std::uintptr_t>(guide.depth.Get()),
                    reinterpret_cast<std::uintptr_t>(
                        guide.motion_vectors.Get()));
                bridge_flight_logger().event(
                    BridgeFlightOperation::fsr_eye_rects,
                    static_cast<std::int64_t>(view_index),
                    pack_rect_16(inputs[view_index].color_rect),
                    pack_rect_16(inputs[view_index].depth_rect),
                    pack_rect_16(inputs[view_index].motion_rect));
                const std::uint32_t motion_flags =
                    (guide.jittered ? 1U : 0U) |
                    (guide.depth_inverted ? 2U : 0U) |
                    (guide.depth_infinite ? 4U : 0U) |
                    (guide.camera_data_valid ? 8U : 0U) |
                    (guide.camera_matrices_valid ? 16U : 0U);
                bridge_flight_logger().event(
                    BridgeFlightOperation::fsr_eye_motion,
                    static_cast<std::int64_t>(view_index),
                    pack_float_pair(guide.scale_x, guide.scale_y),
                    pack_float_pair(guide.jitter_x, guide.jitter_y),
                    pack_u32_pair(
                        std::bit_cast<std::uint32_t>(guide.frame_time_delta_ms),
                        motion_flags));
                const Pose& pose = inputs[view_index].camera_pose;
                bridge_flight_logger().event(
                    BridgeFlightOperation::fsr_eye_pose,
                    static_cast<std::int64_t>(view_index),
                    pack_float_pair(pose.position.x, pose.position.y),
                    pack_float_pair(pose.position.z,
                                    inputs[view_index].camera_fov_vertical),
                    pack_float_pair(guide.camera_near, guide.camera_far));
                bridge_flight_logger().event(
                    BridgeFlightOperation::fsr_eye_orientation,
                    static_cast<std::int64_t>(view_index),
                    pack_float_pair(pose.orientation.x, pose.orientation.y),
                    pack_float_pair(pose.orientation.z, pose.orientation.w),
                    guide.publication);
                const D3D12FieldOfView& fov =
                    current_source.views[view_index].fov;
                bridge_flight_logger().event(
                    BridgeFlightOperation::fsr_eye_fov,
                    static_cast<std::int64_t>(view_index),
                    pack_float_pair(fov.angle_left, fov.angle_right),
                    pack_float_pair(fov.angle_up, fov.angle_down),
                    pack_u32_pair(
                        static_cast<std::uint32_t>(color_description.Format),
                        static_cast<std::uint32_t>(motion_description.Format)));
                const auto& clip = current_source.presentation_transform
                                       .clip_positions[view_index];
                for (std::uint32_t vertex = 0; vertex < 4U; ++vertex) {
                    const std::size_t offset = vertex * 4U;
                    bridge_flight_logger().event(
                        BridgeFlightOperation::fsr_eye_clip_vertex,
                        static_cast<std::int64_t>(view_index),
                        pack_float_pair(clip[offset], clip[offset + 1U]),
                        pack_float_pair(clip[offset + 2U], clip[offset + 3U]),
                        vertex);
                }
            }
        }

        if (!hudless_pair_ready) {
            slot.hudless_source.Reset();
        }
        log_post_hud_admission(
            hudless_pair_ready, display_time,
            slot.hudless_source ? slot.hudless_source->GetDesc().Format
                                : DXGI_FORMAT_UNKNOWN,
            image_description.Format);
        if (bridge_flight_logger().enabled() &&
            ((fsr_hudless_diagnostic_pair++ % 120U) == 0U)) {
            bridge_flight_logger().event(
                BridgeFlightOperation::fsr_hudless_pair,
                hudless_pair_ready ? 1 : 0,
                static_cast<std::uint64_t>(display_time),
                slot.hudless_source
                    ? static_cast<std::uint64_t>(
                          slot.hudless_source->GetDesc().Format)
                    : 0,
                static_cast<std::uint64_t>(image_description.Format));
        }

        // FidelityFX contexts own GPU resources shared by every OFXR work
        // slot. Recreating one while a different slot still references the
        // old context is unsafe even when the current slot itself is free.
        // Wait only for the last submission that actually used those FSR
        // contexts. Prime/pass-through copies use the common bridge fence too,
        // but do not reference the contexts and must not keep moving the reset
        // target forward forever.
        if (fsr_frame_generator->requires_idle_reconfigure(
                std::span<const D3D12FsrEyeInput>(
                    inputs.data(), target_views.size()))) {
            // Once a change within this domain is observed, keep it latched
            // until every older submission using this domain has retired.
            fsr_context_reset_pending[fsr_domain] = true;
        }
        if (fsr_context_reset_pending[fsr_domain]) {
            const std::uint64_t completed = fence->GetCompletedValue();
            const std::uint64_t context_fence =
                last_fsr_context_fence_values[fsr_domain];
            if (completed < context_fence) {
                bridge_flight_logger().event(
                    BridgeFlightOperation::fsr_recovery,
                    DXGI_ERROR_WAS_STILL_DRAWING,
                    1,
                    completed,
                    context_fence);
                return DXGI_ERROR_WAS_STILL_DRAWING;
            }
            fsr_frame_generator->reset();
            fsr_context_reset_pending[fsr_domain] = false;
            last_fsr_context_fence_values[fsr_domain] = 0;
            bridge_flight_logger().event(
                BridgeFlightOperation::fsr_recovery,
                S_OK,
                2,
                completed,
                context_fence);
        }

        if (slot.synthesis_command_list) {
            const HRESULT close_result = slot.synthesis_command_list->Close();
            if (FAILED(close_result)) return close_result;
        }

        ID3D12Resource* generated = nullptr;
        HRESULT result = fsr_frame_generator->dispatch(
            slot.command_list.Get(),
            std::span<const D3D12FsrEyeInput>(inputs.data(), target_views.size()),
            &generated);
        if (FAILED(result) || !generated) return FAILED(result) ? result : E_FAIL;
        active_fsr_domain = fsr_domain;
        recording_uses_fsr_context = true;

        ID3D12Resource* const current_resource = current_source.resource.Get();
        ID3D12Resource* const current_destination =
            current_destinations.empty() ? nullptr
                : current_destinations[current_destination_index].resource.Get();
        create_source_views(slot, generated, current_resource,
            cinema_projection
                ? linear_color_view_format(generated->GetDesc().Format, view_format)
                : view_format);
        if (hudless_pair_ready) {
            D3D12_SHADER_RESOURCE_VIEW_DESC scene_view{};
            scene_view.Format = view_format;
            scene_view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            scene_view.Shader4ComponentMapping =
                D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            scene_view.Texture2DArray.MipLevels = 1;
            scene_view.Texture2DArray.ArraySize = image_description.DepthOrArraySize;
            const auto cpu_start =
                slot.descriptor_heap->GetCPUDescriptorHandleForHeapStart();
            for (UINT slice = 0; slice < image_description.DepthOrArraySize; ++slice) {
                device->CreateShaderResourceView(
                    slot.hudless_source.Get(), &scene_view,
                    offset_cpu_handle(cpu_start,
                        slice * kDescriptorBlockSize + 7U,
                        descriptor_increment));
            }
        }
        const auto current_to_read = transition_barrier(
            current_resource, D3D12_RESOURCE_STATE_COMMON, kShaderReadState);
        slot.command_list->ResourceBarrier(1, &current_to_read);
        if (hudless_pair_ready) {
            const auto scene_to_read = transition_barrier(
                slot.hudless_source.Get(), D3D12_RESOURCE_STATE_COMMON,
                kShaderReadState);
            slot.command_list->ResourceBarrier(1, &scene_to_read);
        }

        ID3D12DescriptorHeap* heaps[] = {slot.descriptor_heap.Get()};
        slot.command_list->SetDescriptorHeaps(1, heaps);
        slot.command_list->SetGraphicsRootSignature(
            cinema_projection
                ? fsr_cinema_root_signature.Get()
                : root_signature.Get());
        slot.command_list->SetPipelineState(
            cinema_projection
                ? fsr_cinema_panel_pipeline.Get()
                : hudless_pair_ready
                    ? fsr_post_hud_pipeline.Get()
                    : fsr_reprojection_pipeline.Get());
        slot.command_list->IASetPrimitiveTopology(
            D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        const auto gpu_start =
            slot.descriptor_heap->GetGPUDescriptorHandleForHeapStart();
        const auto rtv_start = rtv_heap->GetCPUDescriptorHandleForHeapStart();
        const UINT first_rtv = synthetic_destination_index *
            image_description.DepthOrArraySize;

        synthetic_target_state(slot.command_list.Get(), synthetic_destination_index, true);
        SynthesisParameters parameters{};
        parameters.width = static_cast<UINT>(image_description.Width);
        parameters.height = image_description.Height;
        parameters.array_size = image_description.DepthOrArraySize;
        if (synthetic_camera_requested) {
            bool reset_output=false;
            for (UINT view=0;view<current_source.view_count;++view) reset_output |= fsr_frame_generator->output_is_current(view);
            if (reset_output) {
                // SDK reset writes B: keep its real camera, never publish C metadata.
                target_views=std::span<const D3D12ReprojectionView>{current_source.views.data(),current_source.view_count};
                for (UINT view=0;view<current_source.view_count;++view) {
                    midpoint_views[view].pose=current_source.views[view].pose;
                    midpoint_views[view].fov=current_source.views[view].fov;
                }
                synthetic_camera_turned={};
                fsr_pair_in_target_camera=false;
            }
        }
        const auto generated_description = generated->GetDesc();
        parameters.packed_width =
            static_cast<UINT>(generated_description.Width);
        parameters.packed_height = generated_description.Height;
        for (UINT view_index = 0; view_index < target_views.size(); ++view_index) {
            parameters.previous_mappings[view_index] = make_camera_mapping(
                midpoint_views[view_index], target_views[view_index],
                parameters.packed_width, parameters.packed_height,
                parameters.width, parameters.height);
        }
        for (UINT view_index = 0; view_index < target_views.size(); ++view_index) {
            const UINT slice = resolved_array_slice(
                target_views[view_index], view_index, target_views.size(),
                image_description.DepthOrArraySize);
            const UINT descriptor_base = slice * kDescriptorBlockSize;
            slot.command_list->SetGraphicsRootDescriptorTable(
                0, offset_gpu_handle(gpu_start, descriptor_base,
                                     descriptor_increment));
            if (cinema_projection) {
                FsrCinemaPanelParameters cinema_parameters{};
                cinema_parameters.clip_positions =
                    current_source.presentation_transform
                        .clip_positions[view_index];
                if (synthetic_camera_turned[0]) {
                    const auto q=synthetic_camera_rotations[0][view_index];
                    const Quaternion inverse{-q[0],-q[1],-q[2],q[3]};
                    const auto tangents=fov_tangents(target_views[view_index].fov);
                    for (unsigned corner=0;corner<4;++corner) {
                        auto* clip=cinema_parameters.clip_positions.data()+corner*4;
                        const float w=clip[3];
                        const Quaternion ray{std::lerp(tangents[0],tangents[1],(clip[0]/w+1)*0.5F),
                            std::lerp(tangents[2],tangents[3],(1-clip[1]/w)*0.5F),-1,0};
                        const auto turned=multiply(multiply(inverse,ray),Quaternion{q[0],q[1],q[2],q[3]});
                        const float depth=-turned.z*w;
                        const std::array<float,4> result{ (2*(turned.x/-turned.z-tangents[0])/(tangents[1]-tangents[0])-1)*depth,
                            (1-2*(turned.y/-turned.z-tangents[2])/(tangents[3]-tangents[2]))*depth,
                            clip[2]/w*depth,depth};
                        std::copy(result.begin(),result.end(),clip);
                    }
                }
                cinema_parameters.source_rect = {
                    static_cast<float>(inputs[view_index].color_rect.offset_x),
                    static_cast<float>(inputs[view_index].color_rect.offset_y),
                    static_cast<float>(inputs[view_index].color_rect.width),
                    static_cast<float>(inputs[view_index].color_rect.height)};
                cinema_parameters.source_width =
                    static_cast<UINT>(generated_description.Width);
                cinema_parameters.source_height = generated_description.Height;
                cinema_parameters.source_slice = inputs[view_index].output_slice;
                cinema_parameters.padding = witcher_cinema ? 1U : 0U;
                slot.command_list->SetGraphicsRoot32BitConstants(
                    1, kFsrCinemaPanelConstantCount,
                    &cinema_parameters, 0);
            } else {
                slot.command_list->SetGraphicsRootDescriptorTable(
                    1, offset_gpu_handle(gpu_start,
                        descriptor_base + kSrvDescriptorCount,
                        descriptor_increment));
                parameters.slice = slice;
                parameters.view_index = view_index;
                slot.command_list->SetGraphicsRoot32BitConstants(
                    2, kSynthesisConstantCount, &parameters, 0);
            }
            const auto rtv = offset_cpu_handle(
                rtv_start, first_rtv + slice, rtv_increment);
            slot.command_list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            if (cinema_projection) {
                const float black[4]{0.0F, 0.0F, 0.0F, 1.0F};
                slot.command_list->ClearRenderTargetView(
                    rtv, black, 0, nullptr);
                set_viewport_and_scissor(
                    slot.command_list.Get(), {},
                    static_cast<UINT>(image_description.Width),
                    image_description.Height);
                slot.command_list->DrawInstanced(6, 1, 0, 0);
            } else {
                set_viewport_and_scissor(
                    slot.command_list.Get(), target_views[view_index].image_rect,
                    static_cast<UINT>(image_description.Width),
                    image_description.Height);
                slot.command_list->DrawInstanced(3, 1, 0, 0);
            }
            clear_synthetic_marker(
                slot.command_list.Get(), rtv, target_views[view_index],
                static_cast<UINT>(image_description.Width),
                image_description.Height, debug_marker);
        }

        synthetic_target_state(slot.command_list.Get(), synthetic_destination_index, false);
        if (hudless_pair_ready) {
            const auto scene_to_common = transition_barrier(
                slot.hudless_source.Get(), kShaderReadState,
                D3D12_RESOURCE_STATE_COMMON);
            slot.command_list->ResourceBarrier(1, &scene_to_common);
        }
        if (current_destination != nullptr) {
            const std::array<D3D12_RESOURCE_BARRIER, 2> before_copy{
                transition_barrier(current_resource, kShaderReadState,
                                   D3D12_RESOURCE_STATE_COPY_SOURCE),
                transition_barrier(current_destination, release_state,
                                   D3D12_RESOURCE_STATE_COPY_DEST),
            };
            slot.command_list->ResourceBarrier(
                static_cast<UINT>(before_copy.size()), before_copy.data());
            slot.command_list->CopyResource(current_destination, current_resource);
            const std::array<D3D12_RESOURCE_BARRIER, 2> after_copy{
                transition_barrier(current_resource,
                                   D3D12_RESOURCE_STATE_COPY_SOURCE,
                                   D3D12_RESOURCE_STATE_COMMON),
                transition_barrier(current_destination,
                                   D3D12_RESOURCE_STATE_COPY_DEST,
                                   release_state),
            };
            slot.command_list->ResourceBarrier(
                static_cast<UINT>(after_copy.size()), after_copy.data());
        } else {
            const auto current_to_common = transition_barrier(
                current_resource, kShaderReadState, D3D12_RESOURCE_STATE_COMMON);
            slot.command_list->ResourceBarrier(1, &current_to_common);
        }
        return S_OK;
    }

    [[nodiscard]] HRESULT reset_work_slot(WorkSlot& slot) noexcept {
        // acquire_work_slot already established completion before reuse.
        report_eye_order_verdict(slot);
        slot.guide_composer_inputs.reset();
        slot.rife_guide_waits.clear();
        slot.rife_commands_before_generate=false;
        slot.ram_gpu.harvest();
        slot.ram_pair=false;
        recording_uses_fsr_context = false;
        HRESULT result = slot.allocator->Reset();
        if (FAILED(result)) {
            synthesis_enabled = false;
            return result;
        }
        result = slot.command_list->Reset(slot.allocator.Get(), nullptr);
        if (SUCCEEDED(result) && nvidia_gpu_timing_enabled &&
            nvidia_timestamp_heap && !rife) {
            // First mark on the list both backends record into, so the span
            // starts where the GPU starts this pair's work.
            slot.command_list->EndQuery(
                nvidia_timestamp_heap.Get(),
                D3D12_QUERY_TYPE_TIMESTAMP,
                slot.timing_query_base + kSpanBegin);
        }
        if (FAILED(result)) {
            synthesis_enabled = false;
            return result;
        }
        slot.rife_result.reset();
        slot.omit_current_write=false;slot.aer_streamed=slot.aer_early_copy=false;slot.aer_first_fence=0;
        slot.separate_synthetic_ready=slot.optical_first_split=false;
        slot.cancel_history={};
        result = slot.current_copy_allocator->Reset();
        if (FAILED(result)) {
            synthesis_enabled = false;
            return result;
        }
        result = slot.current_copy_command_list->Reset(
            slot.current_copy_allocator.Get(),
            nullptr);
        if (FAILED(result)) {
            synthesis_enabled = false;
            return result;
        }
        if(slot.rife_fallback_list){
            result=slot.rife_fallback_allocator->Reset();if(FAILED(result))return result;
            result=slot.rife_fallback_list->Reset(slot.rife_fallback_allocator.Get(),nullptr);
            if(FAILED(result))return result;
            // Lists not used by prime/repeat still need a closed recording.
            result=slot.rife_fallback_list->Close();if(FAILED(result))return result;
        }
        if (slot.synthesis_command_list) {
            result = slot.synthesis_allocator->Reset();
            if (FAILED(result)) {
                synthesis_enabled = false;
                return result;
            }
            result = slot.synthesis_command_list->Reset(
                slot.synthesis_allocator.Get(),
                nullptr);
            if (FAILED(result)) {
                synthesis_enabled = false;
            }
        }
        return result;
    }

    [[nodiscard]] HRESULT record_prime(
        WorkSlot& slot,
        const RollingSource& source,
        ID3D12Resource* destination) noexcept {
        if (backend == D3D12OpticalFlowBackend::nvidia ||
            generation_mode != D3D12FrameGenerationMode::ofxr) {
            if (destination != nullptr) {
                const std::array<D3D12_RESOURCE_BARRIER, 2> before_copy{
                    transition_barrier(
                        source.resource.Get(),
                        D3D12_RESOURCE_STATE_COMMON,
                        D3D12_RESOURCE_STATE_COPY_SOURCE),
                    transition_barrier(
                        destination,
                        release_state,
                        D3D12_RESOURCE_STATE_COPY_DEST),
                };
                slot.command_list->ResourceBarrier(
                    static_cast<UINT>(before_copy.size()),
                    before_copy.data());
                slot.command_list->CopyResource(destination, source.resource.Get());
                const std::array<D3D12_RESOURCE_BARRIER, 2> after_copy{
                    transition_barrier(
                        source.resource.Get(),
                        D3D12_RESOURCE_STATE_COPY_SOURCE,
                        D3D12_RESOURCE_STATE_COMMON),
                    transition_barrier(
                        destination,
                        D3D12_RESOURCE_STATE_COPY_DEST,
                        release_state),
                };
                slot.command_list->ResourceBarrier(
                    static_cast<UINT>(after_copy.size()),
                    after_copy.data());
            }
            return slot.synthesis_command_list ? slot.synthesis_command_list->Close() : S_OK;
        }

        create_source_views(
            slot,
            source.resource.Get(),
            source.resource.Get());
        if (destination != nullptr) {
            const std::array<D3D12_RESOURCE_BARRIER, 2> before_copy{
                transition_barrier(
                    source.resource.Get(),
                    D3D12_RESOURCE_STATE_COMMON,
                    kShaderReadState),
                transition_barrier(
                    destination,
                    release_state,
                    D3D12_RESOURCE_STATE_COPY_DEST),
            };
            slot.command_list->ResourceBarrier(
                static_cast<UINT>(before_copy.size()),
                before_copy.data());
        } else {
            const auto source_to_read = transition_barrier(
                source.resource.Get(),
                D3D12_RESOURCE_STATE_COMMON,
                kShaderReadState);
            slot.command_list->ResourceBarrier(1, &source_to_read);
        }

        if(fidelityfx_packed_readable) {
            const auto to_write=transition_barrier(packed_color.Get(),
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            slot.command_list->ResourceBarrier(1,&to_write);
        }
        fidelityfx_packed_readable=true;
        ID3D12DescriptorHeap* heaps[] = {slot.descriptor_heap.Get()};
        slot.command_list->SetDescriptorHeaps(1, heaps);
        slot.command_list->SetComputeRootSignature(root_signature.Get());
        const D3D12_GPU_DESCRIPTOR_HANDLE gpu_start =
            slot.descriptor_heap->GetGPUDescriptorHandleForHeapStart();
        slot.command_list->SetComputeRootDescriptorTable(0, gpu_start);
        slot.command_list->SetComputeRootDescriptorTable(
            1,
            offset_gpu_handle(
                gpu_start,
                kSrvDescriptorCount,
                descriptor_increment));
        slot.command_list->SetPipelineState(nvidia_options.hybrid ? hybrid_pack_pipeline.Get() : pack_pipeline.Get());

        SynthesisParameters parameters{};
        parameters.synthesis_flags = packed_synthesis_fraction(synthetic_fraction) |
            flow_input_flags(view_format, nvidia_options.input_encoding) |
            (backend == D3D12OpticalFlowBackend::nvidia && nvidia_options.pose_compensated_input ? 4U : 0U);
        parameters.width = static_cast<UINT>(image_description.Width);
        parameters.height = image_description.Height;
        parameters.array_size = image_description.DepthOrArraySize;
        parameters.packed_width = packed_width;
        parameters.packed_height = packed_height;
        parameters.packed_eye_stride = packed_eye_stride;
        parameters.flow_width = flow_width;
        parameters.flow_height = flow_height;
        parameters.flow_block_size = flow_block_size;
        for (UINT view_index = 0; view_index < source.view_count;
             ++view_index) {
            parameters.previous_mappings[view_index] = make_camera_mapping(
                source.views[view_index],
                source.views[view_index],
                static_cast<UINT>(image_description.Width),
                image_description.Height);
        }
        slot.command_list->SetComputeRoot32BitConstants(
            2,
            kSynthesisConstantCount,
            &parameters,
            0);
        slot.command_list->Dispatch(
            (packed_width + 7U) / 8U,
            (packed_height + 7U) / 8U,
            1);

        const D3D12_RESOURCE_BARRIER before_fidelityfx = transition_barrier(
            packed_color.Get(),
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        slot.command_list->ResourceBarrier(1, &before_fidelityfx);

        // FidelityFX suppresses optical flow through frame index five. Seed
        // its temporal history with the prime frame so the first real A/B pair
        // reaches the first usable B dispatch without presenting warm-up flow.
        for (UINT seed_index = 0; seed_index < 6U; ++seed_index) {
            const HRESULT seed_result = dispatch_fidelityfx(
                slot.command_list.Get(),
                FFX_RESOURCE_STATE_UNORDERED_ACCESS);
            if (FAILED(seed_result)) {
                return seed_result;
            }
        }
        if (destination != nullptr) {
            const D3D12_RESOURCE_BARRIER before_source_copy = transition_barrier(
                source.resource.Get(),
                kShaderReadState,
                D3D12_RESOURCE_STATE_COPY_SOURCE);
            slot.command_list->ResourceBarrier(1, &before_source_copy);
            slot.command_list->CopyResource(destination, source.resource.Get());
            const std::array<D3D12_RESOURCE_BARRIER, 2> after_copy{
                transition_barrier(
                    source.resource.Get(),
                    D3D12_RESOURCE_STATE_COPY_SOURCE,
                    D3D12_RESOURCE_STATE_COMMON),
                transition_barrier(
                    destination,
                    D3D12_RESOURCE_STATE_COPY_DEST,
                    release_state),
            };
            slot.command_list->ResourceBarrier(
                static_cast<UINT>(after_copy.size()),
                after_copy.data());
        } else {
            const auto source_to_common = transition_barrier(
                source.resource.Get(),
                kShaderReadState,
                D3D12_RESOURCE_STATE_COMMON);
            slot.command_list->ResourceBarrier(1, &source_to_common);
        }
        return S_OK;
    }

    [[nodiscard]] HRESULT dispatch_fidelityfx(
        ID3D12GraphicsCommandList* command_list,
        FfxResourceStates output_state) noexcept {
        FfxOpticalflowDispatchDescription dispatch{};
        dispatch.commandList = ffxGetCommandListDX12(command_list);
        dispatch.color = ffxGetResourceDX12(
            packed_color.Get(),
            ffxGetResourceDescriptionDX12(packed_color.Get()),
            L"XRFG packed color",
            FFX_RESOURCE_STATE_COMPUTE_READ);
        dispatch.opticalFlowVector = ffxGetResourceDX12(
            optical_flow_vector.Get(),
            ffxGetResourceDescriptionDX12(optical_flow_vector.Get()),
            L"XRFG FidelityFX optical flow",
            output_state);
        dispatch.opticalFlowSCD = ffxGetResourceDX12(
            optical_flow_scene_change.Get(),
            ffxGetResourceDescriptionDX12(optical_flow_scene_change.Get()),
            L"XRFG FidelityFX scene change",
            output_state);
        dispatch.reset = false;
        dispatch.backbufferTransferFunction =
            FFX_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
        dispatch.minMaxLuminance = {0.0F, 1.0F};
        return ffx_result(ffxOpticalflowContextDispatch(
            &ffx_context,
            &dispatch));
    }

    // Raw A=(L0,R1), B=(L2,R3), midpoint S=(L1,R2).
    // Preserve logical eyes: first=(L1,R1), second=(L2,R2).
    // Save S's newer eye into B BEFORE replacing S with raw A's endpoint.
    // Alternating delivery already yields a coherent S; B is not published.
    void record_ofr_endpoints(ID3D12GraphicsCommandList* list,
        ID3D12Resource* raw_previous, ID3D12Resource* synthetic,
        ID3D12Resource* current, std::span<const D3D12ReprojectionView> views) noexcept {
        if(!nvidia_options.ofr || !ofr_paired) return;
        const unsigned newer=nvidia_options.ofr_swap?0:1;
        for(UINT index=0;index<views.size();++index) {
            const auto& view=views[index];
            if(view.logical_eye!=newer) continue;
            const auto desc=raw_previous->GetDesc();
            const UINT slice=view.array_slice==UINT32_MAX?index:view.array_slice;
            const auto rect=view.image_rect;
            const UINT x=rect.width?rect.offset_x:0, y=rect.height?rect.offset_y:0;
            const UINT w=rect.width?rect.width:static_cast<UINT>(desc.Width);
            const UINT h=rect.height?rect.height:desc.Height;
            D3D12_TEXTURE_COPY_LOCATION a{},s{},b{};
            a.pResource=raw_previous;s.pResource=synthetic;b.pResource=current;
            a.Type=s.Type=b.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            a.SubresourceIndex=s.SubresourceIndex=b.SubresourceIndex=slice*desc.MipLevels;
            const D3D12_BOX box{x,y,0,x+w,y+h,1};
            auto barrier=transition_barrier(synthetic,release_state,D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->ResourceBarrier(1,&barrier);
            list->CopyTextureRegion(&b,x,y,0,&s,&box);
            const std::array<D3D12_RESOURCE_BARRIER,2> middle{
                transition_barrier(synthetic,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COPY_DEST),
                transition_barrier(raw_previous,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE)};
            list->ResourceBarrier(static_cast<UINT>(middle.size()),middle.data());
            list->CopyTextureRegion(&s,x,y,0,&a,&box);
            const std::array<D3D12_RESOURCE_BARRIER,2> finish{
                transition_barrier(synthetic,D3D12_RESOURCE_STATE_COPY_DEST,release_state),
                transition_barrier(raw_previous,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON)};
            list->ResourceBarrier(static_cast<UINT>(finish.size()),finish.data());
        }
    }

    [[nodiscard]] HRESULT record_nvidia_pair(
        WorkSlot& slot,
        const RollingSource& previous_source,
        const RollingSource& current_source,
        std::span<const D3D12ReprojectionView> target_views,
        std::uint32_t synthetic_destination_index,
        std::uint32_t current_destination_index,
        const std::optional<OverlayPlacement>& debug_marker,
        // Hybrid: the game's vectors, composed per pixel with NVIDIA's flow.
        const DlssMotionVectorSet* guides = nullptr) noexcept {
        if (slot.synthesis_command_list == nullptr) {
            return E_UNEXPECTED;
        }
        // The guide eye each view reads, as the FidelityFX hybrid picks it.
        const auto guide_eye = [&](UINT view_index, UINT slice) noexcept {
            return hybrid_guide_eye(*guides, view_index, slice, target_views.size());
        };
        if (guides) {
            for (UINT view_index = 0; view_index < static_cast<UINT>(target_views.size()); ++view_index) {
                const UINT slice = resolved_array_slice(target_views[view_index], view_index,
                    target_views.size(), image_description.DepthOrArraySize);
                if (guide_eye(view_index, slice) >= guides->eye_count) return E_INVALIDARG;
            }
        }
        dred_marker(slot.command_list.Get(), "OFXR NVIDIA pack begin");
        slot.ram_pair=true;
        slot.ram_source_identity=reinterpret_cast<UINT64>(current_source.producer_fence.Get());
        slot.ram_source_serial=current_source.ticket.serial;
        slot.ram_gpu.mark(slot.command_list.Get(),0);
        ID3D12Resource* const previous_resource = previous_source.resource.Get();
        ID3D12Resource* const current_resource = current_source.resource.Get();
        ID3D12Resource* const current_destination =
            current_destinations.empty() ? nullptr
                : current_destinations[current_destination_index].resource.Get();
        create_source_views(slot, previous_resource, current_resource, DXGI_FORMAT_UNKNOWN,
            guides ? guides->eye_count : 0);
        if (guides) {
            const HRESULT views = create_game_motion_views(slot, *guides,
                static_cast<UINT>(target_views.size()), target_views);
            if (FAILED(views)) return views;
            // A double-wide image has one NVIDIA flow for both eyes, but each
            // guide eye reads from a block of its own: give the extra blocks
            // that flow too.
            D3D12_SHADER_RESOURCE_VIEW_DESC flow_view{};
            flow_view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            flow_view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            flow_view.Texture2D.MipLevels = 1;
            const D3D12_CPU_DESCRIPTOR_HANDLE cpu_start =
                slot.descriptor_heap->GetCPUDescriptorHandleForHeapStart();
            for (UINT block = image_description.DepthOrArraySize; block < guides->eye_count; ++block) {
                const UINT base = block * kDescriptorBlockSize;
                NvidiaEyeResources& eye = slot.nvidia_eyes[image_description.DepthOrArraySize - 1U];
                flow_view.Format = DXGI_FORMAT_R16G16_SINT;
                device->CreateShaderResourceView(eye.flow.Get(), &flow_view,
                    offset_cpu_handle(cpu_start, base + 2, descriptor_increment));
                device->CreateShaderResourceView(nvidia_options.bidirectional ? eye.backward_flow.Get() : nullptr,
                    &flow_view, offset_cpu_handle(cpu_start, base + 4, descriptor_increment));
                flow_view.Format = DXGI_FORMAT_R8_UINT;
                device->CreateShaderResourceView(eye.cost.Get(), &flow_view,
                    offset_cpu_handle(cpu_start, base + 3, descriptor_increment));
                device->CreateShaderResourceView(nvidia_options.bidirectional ? eye.backward_cost.Get() : nullptr,
                    &flow_view, offset_cpu_handle(cpu_start, base + 5, descriptor_increment));
            }
        }
        if (nvidia_gpu_timing_enabled) {
            slot.timing_metadata = {};
            slot.timing_metadata.previous_serial = previous_source.ticket.serial;
            slot.timing_metadata.current_serial = current_source.ticket.serial;
            slot.timing_metadata.eye_count = image_description.DepthOrArraySize;
            slot.command_list->EndQuery(
                nvidia_timestamp_heap.Get(),
                D3D12_QUERY_TYPE_TIMESTAMP,
                slot.timing_query_base + kNvidiaTimestampPackBegin);
        }

        std::array<D3D12_RESOURCE_BARRIER,
                   2U + 2U * kMaxReprojectionViews> before_pack{};
        UINT before_pack_count = 0;
        before_pack[before_pack_count++] = transition_barrier(
            previous_resource,
            D3D12_RESOURCE_STATE_COMMON,
            kShaderReadState);
        before_pack[before_pack_count++] = transition_barrier(
            current_resource,
            D3D12_RESOURCE_STATE_COMMON,
            kShaderReadState);
        for (UINT eye_index = 0;
             eye_index < image_description.DepthOrArraySize;
             ++eye_index) {
            NvidiaEyeResources& eye = slot.nvidia_eyes[eye_index];
            before_pack[before_pack_count++] = transition_barrier(
                eye.previous_input.Get(),
                D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            before_pack[before_pack_count++] = transition_barrier(
                eye.current_input.Get(),
                D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        }
        slot.command_list->ResourceBarrier(before_pack_count, before_pack.data());

        ID3D12DescriptorHeap* heaps[] = {slot.descriptor_heap.Get()};
        slot.command_list->SetDescriptorHeaps(1, heaps);
        slot.command_list->SetComputeRootSignature(root_signature.Get());
        const D3D12_GPU_DESCRIPTOR_HANDLE gpu_start =
            slot.descriptor_heap->GetGPUDescriptorHandleForHeapStart();
        slot.command_list->SetPipelineState(nvidia_options.hybrid
            ? (nvidia_input_format == DXGI_FORMAT_R8_UNORM
                ? hybrid_nvidia_luma_pack_pipeline.Get() : hybrid_nvidia_pack_pipeline.Get())
            : (nvidia_input_format == DXGI_FORMAT_R8_UNORM
                ? nvidia_luma_pack_pipeline.Get() : nvidia_pack_pipeline.Get()));

        SynthesisParameters parameters{};
        parameters.synthesis_flags = packed_synthesis_fraction(synthetic_fraction) |
            flow_input_flags(view_format, nvidia_options.input_encoding) |
            (backend == D3D12OpticalFlowBackend::nvidia && nvidia_options.pose_compensated_input ? 4U : 0U);
        parameters.width = static_cast<UINT>(image_description.Width);
        parameters.height = image_description.Height;
        parameters.array_size = image_description.DepthOrArraySize;
        parameters.packed_width = packed_width;
        parameters.packed_height = packed_height;
        parameters.packed_eye_stride = packed_eye_stride;
        parameters.flow_width = flow_width;
        parameters.flow_height = flow_height;
        parameters.flow_block_size = flow_block_size;
        // The pack warps A into B's own camera; the synthetic's is applied
        // per composition draw.
        for (UINT view_index = 0;
             view_index < static_cast<UINT>(target_views.size());
             ++view_index) {
            parameters.previous_mappings[view_index] = make_camera_mapping(
                previous_source.views[view_index],
                current_source.views[view_index],
                static_cast<UINT>(image_description.Width),
                image_description.Height);
        }
        const auto view_mappings = parameters.previous_mappings;
        for (UINT eye_index = 0;
             eye_index < image_description.DepthOrArraySize;
             ++eye_index) {
            parameters.slice = eye_index;
            const D3D12_GPU_DESCRIPTOR_HANDLE block = offset_gpu_handle(
                gpu_start,
                eye_index * kDescriptorBlockSize,
                descriptor_increment);
            slot.command_list->SetComputeRootDescriptorTable(0, block);
            slot.command_list->SetComputeRootDescriptorTable(
                1,
                offset_gpu_handle(
                    block,
                    kSrvDescriptorCount,
                    descriptor_increment));
            slot.command_list->SetComputeRoot32BitConstants(
                2,
                kSynthesisConstantCount,
                &parameters,
                0);
            slot.command_list->Dispatch(
                (packed_width + 7U) / 8U,
                (packed_height + 7U) / 8U,
                1);
        }

        std::array<D3D12_RESOURCE_BARRIER,
                   2U * kMaxReprojectionViews> uav_barriers{};
        UINT uav_barrier_count = 0;
        for (UINT eye_index = 0;
             eye_index < image_description.DepthOrArraySize;
             ++eye_index) {
            NvidiaEyeResources& eye = slot.nvidia_eyes[eye_index];
            uav_barriers[uav_barrier_count++] =
                uav_barrier(eye.previous_input.Get());
            uav_barriers[uav_barrier_count++] =
                uav_barrier(eye.current_input.Get());
        }
        slot.command_list->ResourceBarrier(
            uav_barrier_count,
            uav_barriers.data());

        std::array<D3D12_RESOURCE_BARRIER,
                   2U + 2U * kMaxReprojectionViews> after_pack{};
        UINT after_pack_count = 0;
        after_pack[after_pack_count++] = transition_barrier(
            previous_resource,
            kShaderReadState,
            D3D12_RESOURCE_STATE_COMMON);
        after_pack[after_pack_count++] = transition_barrier(
            current_resource,
            kShaderReadState,
            D3D12_RESOURCE_STATE_COMMON);
        for (UINT eye_index = 0;
             eye_index < image_description.DepthOrArraySize;
             ++eye_index) {
            NvidiaEyeResources& eye = slot.nvidia_eyes[eye_index];
            after_pack[after_pack_count++] = transition_barrier(
                eye.previous_input.Get(),
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_COMMON);
            after_pack[after_pack_count++] = transition_barrier(
                eye.current_input.Get(),
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_COMMON);
        }
        slot.command_list->ResourceBarrier(after_pack_count, after_pack.data());
        dred_marker(slot.command_list.Get(), "OFXR NVIDIA pack complete");
        slot.ram_gpu.mark(slot.command_list.Get(),1);
        if (nvidia_gpu_timing_enabled) {
            slot.command_list->EndQuery(
                nvidia_timestamp_heap.Get(),
                D3D12_QUERY_TYPE_TIMESTAMP,
                slot.timing_query_base + kNvidiaTimestampPackEnd);
        }

        ID3D12GraphicsCommandList* const synthesis =
            slot.synthesis_command_list.Get();
        dred_marker(synthesis, "OFXR NVIDIA composition begin");
        slot.ram_gpu.mark(synthesis,2);
        if (nvidia_gpu_timing_enabled) {
            synthesis->EndQuery(
                nvidia_timestamp_heap.Get(),
                D3D12_QUERY_TYPE_TIMESTAMP,
                slot.timing_query_base +
                    kNvidiaTimestampCompositionBegin);
        }
        std::array<D3D12_RESOURCE_BARRIER,
                   2U + 4U * kMaxReprojectionViews> before_synthesis{};
        UINT before_synthesis_count = 0;
        before_synthesis[before_synthesis_count++] = transition_barrier(
            previous_resource,
            D3D12_RESOURCE_STATE_COMMON,
            kShaderReadState);
        before_synthesis[before_synthesis_count++] = transition_barrier(
            current_resource,
            D3D12_RESOURCE_STATE_COMMON,
            kShaderReadState);
        for (UINT eye_index = 0;
             eye_index < image_description.DepthOrArraySize;
             ++eye_index) {
            NvidiaEyeResources& eye = slot.nvidia_eyes[eye_index];
            before_synthesis[before_synthesis_count++] = transition_barrier(
                eye.flow.Get(),
                D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            before_synthesis[before_synthesis_count++] = transition_barrier(
                eye.cost.Get(),
                D3D12_RESOURCE_STATE_COMMON,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            if (nvidia_options.bidirectional) {
                before_synthesis[before_synthesis_count++] = transition_barrier(
                    eye.backward_flow.Get(),
                    D3D12_RESOURCE_STATE_COMMON,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                before_synthesis[before_synthesis_count++] = transition_barrier(
                    eye.backward_cost.Get(),
                    D3D12_RESOURCE_STATE_COMMON,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            }
        }
        synthesis->ResourceBarrier(
            before_synthesis_count,
            before_synthesis.data());

        synthesis->SetDescriptorHeaps(1, heaps);
        synthesis->SetGraphicsRootSignature(root_signature.Get());
        if(flat_panel)parameters.synthesis_flags|=128U;
        // The guides' motion is read by the hybrid composition.
        const auto motion_barriers = [&](ID3D12GraphicsCommandList* list, bool to_read) {
            if (guides) guide_motion_barriers(list, *guides, to_read);
        };
        motion_barriers(synthesis, true);
        // Hybrid's depth search: keep guide depth in shader-read state whenever
        // guides are bound (no-depth-search shaders still read GameDepth), and
        // clear any stale splat/graze descriptors on this idle slot when off.
        const bool depth_search_on = depth_search_requested();
        release_depth_splat_if_disabled(depth_search_on);
        const bool depth_search = guides && depth_search_on;
        if (guides) guide_depth_barriers(synthesis, *guides, true);
        if (!depth_search) clear_depth_splat_descriptors(slot);
        const DepthSplatPlan depth_splat_plan = depth_search
            ? record_depth_splat(slot, synthesis, *guides, parameters, target_views)
            : DepthSplatPlan{};
        const auto& depth_splat_flags = depth_splat_plan.flags;
        // Hybrid's HUD fix: the still mask, every pair's. Its flags survive
        // each output's reset of the upper bits.
        const UINT hud_fix = guides
            ? record_still_mask(slot, synthesis, *guides, parameters, target_views) : 0U;
        parameters.synthesis_flags |= hud_fix;
        autonomous::MouseMotionSample cursor_mouse{};
        const bool cursor_fix = guides && !flat_panel &&
            record_cursor_track(slot, synthesis, *guides, parameters, target_views,
                previous_resource, current_resource, cursor_mouse);
        // 0.2 V546: the eye order of two streams nothing else tells apart.
        const bool eye_order = guides && record_eye_order(slot, synthesis, *guides, parameters,
            previous_resource, current_resource);
        static_cast<void>(eye_order);
        const bool any_depth_splat = depth_splat_plan.active;
        ID3D12PipelineState* const nvidia_optical_only_pipeline = nvidia_options.bidirectional
            ? nvidia_bidirectional_graphics_pipeline.Get()
            : nvidia_graphics_pipeline.Get();
        ID3D12PipelineState* const nvidia_periph_nods_pipeline = guides
            ? (nvidia_options.bidirectional
                   ? hybrid_nvidia_bidirectional_graphics_pipeline.Get()
                   : hybrid_nvidia_graphics_pipeline.Get())
            : nvidia_optical_only_pipeline;
        ID3D12PipelineState* const nvidia_periph_depth_pipeline = guides
            ? (nvidia_options.bidirectional
                   ? hybrid_nvidia_bidirectional_depth_graphics_pipeline.Get()
                   : hybrid_nvidia_depth_graphics_pipeline.Get())
            : nvidia_periph_nods_pipeline;
        ID3D12PipelineState* const nvidia_fov_pipeline = guides
            ? (nvidia_options.bidirectional
                   ? hybrid_nvidia_bidirectional_foveated_graphics_pipeline.Get()
                   : hybrid_nvidia_foveated_graphics_pipeline.Get())
            : nvidia_periph_nods_pipeline;
        ID3D12PipelineState* const nvidia_initial_pipeline =
            any_depth_splat ? nvidia_periph_depth_pipeline : nvidia_periph_nods_pipeline;
        ID3D12PipelineState* active_pipeline = nvidia_initial_pipeline;
        synthesis->SetPipelineState(active_pipeline);
        dred_marker(synthesis, "OFXR NVIDIA composition draw");
        synthesis->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        ID3D12GraphicsCommandList* draw_commands = synthesis;
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv_start =
            rtv_heap->GetCPUDescriptorHandleForHeapStart();
        for (UINT output = 0; output < synthetic_output_count(); ++output) {
            if (output == 1 && slot.optical_first_split) {
                // Stream S1 before S2/B on the existing B-copy list, leaving
                // shared guide/depth textures in their declared state between
                // independently submitted per-eye S1 stages.
                motion_barriers(draw_commands, false);
                if (guides) guide_depth_barriers(draw_commands, *guides, false);
                draw_commands = slot.current_copy_command_list.Get();
                motion_barriers(draw_commands, true);
                if (guides) guide_depth_barriers(draw_commands, *guides, true);
                draw_commands->SetDescriptorHeaps(1, heaps);
                draw_commands->SetGraphicsRootSignature(root_signature.Get());
                active_pipeline = nvidia_initial_pipeline;
                draw_commands->SetPipelineState(active_pipeline);
                draw_commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            }
            if (output >= 1U && depth_splat_plan.active) {
                record_depth_splat_output(slot, draw_commands, depth_splat_plan, output);
                draw_commands->SetGraphicsRootSignature(root_signature.Get());
                active_pipeline = nullptr;
                draw_commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            }
            const UINT output_destination = synthetic_output_destination(output, synthetic_destination_index);
            parameters.synthesis_flags = (parameters.synthesis_flags & 0xFFU) |
                packed_synthesis_fraction(synthetic_output_fraction(output));
            const UINT first_rtv = slot.aer_early_copy ? current_rtv_base+current_destination_index*image_description.DepthOrArraySize
                : output_destination*image_description.DepthOrArraySize;
            if(slot.aer_early_copy) {
                const auto barrier=transition_barrier(current_destination,release_state,D3D12_RESOURCE_STATE_RENDER_TARGET);
                draw_commands->ResourceBarrier(1,&barrier);
            } else synthetic_target_state(draw_commands, output_destination, true);
            for (UINT view_index = 0;
                 view_index < static_cast<UINT>(target_views.size());
                 ++view_index) {
                const UINT slice = resolved_array_slice(
                    target_views[view_index],
                    view_index,
                    target_views.size(),
                    image_description.DepthOrArraySize);
                parameters.slice = slice;
                parameters.view_index = view_index;
                parameters.previous_mappings = view_mappings;
                apply_synthetic_camera(parameters, output, view_index);
                const UINT descriptor_block = guides ? guide_eye(view_index, slice) : slice;
                const DlssMotionVectorFrame* view_guide = nullptr;
                ID3D12PipelineState* view_periph_pso = nvidia_periph_nods_pipeline;
                ID3D12PipelineState* view_center_pso = nvidia_fov_pipeline;
                const std::array<float, 4>* view_fovea_uv = nullptr;
                int view_fovea_eye = -1;
                if (guides) {
                    // As the FidelityFX hybrid.
                    view_guide = guides->eyes[descriptor_block].get();
                    apply_hybrid_guide_constants(parameters, *view_guide);
                    const UINT eye_splat = descriptor_block < kMaxReprojectionViews ? depth_splat_flags[descriptor_block] : 0U;
                    parameters.synthesis_flags = (parameters.synthesis_flags &
                        ~(kDepthSplatFlag | kDepthSplatOutputsMask | kDepthSplatInsetFlag | kDepthSplatOutputMask)) |
                        eye_splat;
                    const auto& eye_rect = target_views[view_index].image_rect;
                    const bool has_inset = usable_foveated_inset(*view_guide);
                    // On high-resolution foveated eyes (>=16 MP/eye, e.g. MSFS 5K-7K),
                    // keep full Depth Search inside the sharp foveated inset (+ margin)
                    // while running the lightweight no-depth shader on the 4 outer
                    // low-res peripheral strips (~85-91% of eye pixels).
                    const bool high_res_foveated_periph = has_inset &&
                        static_cast<std::uint64_t>(eye_rect.width) * eye_rect.height >= 16000000ULL;
                    const bool ofxr_foveated_depth_split = !has_inset && eye_splat != 0U &&
                        descriptor_block < kMaxReprojectionViews && slot.fovea_uv_valid[descriptor_block];
                    if (view_guide->foveated_inset_only && has_inset) {
                        // Fovea-only DLSS guides (no peripheral DLSS stream):
                        // outer 4 strips run pure NVIDIA Optical Flow; center
                        // scissor rect runs Hybrid with inset guides + depth splat.
                        view_periph_pso = nvidia_optical_only_pipeline;
                        view_center_pso = nvidia_fov_pipeline;
                    } else if (ofxr_foveated_depth_split) {
                        view_periph_pso = nvidia_periph_nods_pipeline;
                        view_center_pso = nvidia_periph_depth_pipeline;
                        view_fovea_uv = &slot.fovea_uv_bounds[descriptor_block];
                        view_fovea_eye = slot.fovea_physical_eye[descriptor_block];
                    } else {
                        view_periph_pso = (eye_splat != 0U && !high_res_foveated_periph)
                            ? nvidia_periph_depth_pipeline : nvidia_periph_nods_pipeline;
                    }
                }
                const D3D12_GPU_DESCRIPTOR_HANDLE block = offset_gpu_handle(
                    gpu_start,
                    descriptor_block * kDescriptorBlockSize,
                    descriptor_increment);
                draw_commands->SetGraphicsRootDescriptorTable(0, block);
                draw_commands->SetGraphicsRootDescriptorTable(
                    1,
                    offset_gpu_handle(
                        block,
                        kSrvDescriptorCount,
                        descriptor_increment));
                draw_commands->SetGraphicsRoot32BitConstants(
                    2,
                    kSynthesisConstantCount,
                    &parameters,
                    0);
                const D3D12_CPU_DESCRIPTOR_HANDLE rtv = offset_cpu_handle(
                    rtv_start,
                    first_rtv + slice,
                    rtv_increment);
                draw_commands->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
                draw_hybrid_view_with_foveated_scissor(
                    draw_commands,
                    active_pipeline,
                    view_periph_pso,
                    view_center_pso,
                    view_guide,
                    target_views[view_index],
                    output,
                    view_index,
                    view_fovea_uv,
                    view_fovea_eye);
                if (cursor_fix) {
                    record_cursor_apply(slot, draw_commands, active_pipeline, parameters,
                        view_guide, target_views[view_index], view_index, slice, output, cursor_mouse);
                }
                clear_synthetic_marker(draw_commands, rtv, target_views[view_index],
                    static_cast<UINT>(image_description.Width), image_description.Height, debug_marker);
            }
            if(slot.aer_early_copy) {
                const auto barrier=transition_barrier(current_destination,D3D12_RESOURCE_STATE_RENDER_TARGET,release_state);
                draw_commands->ResourceBarrier(1,&barrier);
            } else synthetic_target_state(draw_commands, output_destination, false);
        }
        motion_barriers(draw_commands, false);
        if (guides) guide_depth_barriers(draw_commands, *guides, false);

        std::array<D3D12_RESOURCE_BARRIER,
                   3U + 4U * kMaxReprojectionViews> before_current_copy{};
        UINT before_current_copy_count = 0;
        for (UINT eye_index = 0;
             eye_index < image_description.DepthOrArraySize;
             ++eye_index) {
            NvidiaEyeResources& eye = slot.nvidia_eyes[eye_index];
            before_current_copy[before_current_copy_count++] =
                transition_barrier(
                    eye.flow.Get(),
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                    D3D12_RESOURCE_STATE_COMMON);
            before_current_copy[before_current_copy_count++] =
                transition_barrier(
                    eye.cost.Get(),
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                    D3D12_RESOURCE_STATE_COMMON);
            if (nvidia_options.bidirectional) {
                before_current_copy[before_current_copy_count++] =
                    transition_barrier(
                        eye.backward_flow.Get(),
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                        D3D12_RESOURCE_STATE_COMMON);
                before_current_copy[before_current_copy_count++] =
                    transition_barrier(
                        eye.backward_cost.Get(),
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                        D3D12_RESOURCE_STATE_COMMON);
            }
        }
        before_current_copy[before_current_copy_count++] = transition_barrier(
            previous_resource,
            kShaderReadState,
            D3D12_RESOURCE_STATE_COMMON);
        draw_commands->ResourceBarrier(
            before_current_copy_count,
            before_current_copy.data());
        if (nvidia_gpu_timing_enabled && nvidia_timestamp_heap) {
            // Last mark of the pair's synthesis, before the current copy
            // that is submitted separately. The span therefore covers
            // exactly the work the synthetic frame is waiting on.
            draw_commands->EndQuery(
                nvidia_timestamp_heap.Get(),
                D3D12_QUERY_TYPE_TIMESTAMP,
                slot.timing_query_base + kSpanEnd);
        }
        if(slot.aer_early_copy) {
            // S needs raw previous R1, not current R3. This independent copy
            // list executes before the current-input GPU wait. Generation
            // writes R2 straight to B, so S is never touched afterwards.
            const auto restore=transition_barrier(current_resource,kShaderReadState,D3D12_RESOURCE_STATE_COMMON);
            synthesis->ResourceBarrier(1,&restore);
            auto* first=synthetic_destinations[synthetic_destination_index].resource.Get();
            const std::array<D3D12_RESOURCE_BARRIER,2> before{
                transition_barrier(previous_resource,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE),
                transition_barrier(first,release_state,D3D12_RESOURCE_STATE_COPY_DEST)};
            slot.current_copy_command_list->ResourceBarrier(2,before.data());
            slot.current_copy_command_list->CopyResource(first,previous_resource);
            const std::array<D3D12_RESOURCE_BARRIER,2> after{
                transition_barrier(previous_resource,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON),
                transition_barrier(first,D3D12_RESOURCE_STATE_COPY_DEST,release_state)};
            slot.current_copy_command_list->ResourceBarrier(2,after.data());
        } else {
        // The copy's own transitions travel with the copy, so the resources
        // are left in their normal states while it waits to be submitted.
        if (current_destination != nullptr) {
            const std::array<D3D12_RESOURCE_BARRIER, 2> before_copy_states{
                transition_barrier(
                    current_resource,
                    kShaderReadState,
                    D3D12_RESOURCE_STATE_COPY_SOURCE),
                transition_barrier(
                    current_destination,
                    release_state,
                    D3D12_RESOURCE_STATE_COPY_DEST),
            };
            slot.current_copy_command_list->ResourceBarrier(
                static_cast<UINT>(before_copy_states.size()),
                before_copy_states.data());
            // Recorded here but submitted only after the synthetic frame has gone
            // to the runtime; see flush_current_copy.
            dred_marker(slot.current_copy_command_list.Get(), "OFXR NVIDIA current copy");
            if(!slot.omit_current_write)slot.current_copy_command_list->CopyResource(
                current_destination,
                current_resource);

            // DIAGNOSTIC. The real frame is otherwise indistinguishable from one
            // that never arrived: the purple marker rides only on the synthetic,
            // so a steady purple square means either "only synthetics are shown"
            // or "both are shown and 45 Hz reads as steady". Green, offset to the
            // right of the purple one, separates those two readings in one look.
            if (debug_marker) {
                constexpr float green[4]{0.0F, 0.9F, 0.2F, 1.0F};
                const auto marker_to_rt = transition_barrier(
                    current_destination,
                    D3D12_RESOURCE_STATE_COPY_DEST,
                    D3D12_RESOURCE_STATE_RENDER_TARGET);
                slot.current_copy_command_list->ResourceBarrier(1, &marker_to_rt);
                const D3D12_CPU_DESCRIPTOR_HANDLE marker_rtv_start =
                    rtv_heap->GetCPUDescriptorHandleForHeapStart();
                const UINT marker_first_rtv = current_rtv_base +
                    current_destination_index * image_description.DepthOrArraySize;
                for (UINT marker_view = 0;
                     marker_view < static_cast<UINT>(target_views.size());
                     ++marker_view) {
                    const UINT marker_slice = resolved_array_slice(
                        target_views[marker_view],
                        marker_view,
                        target_views.size(),
                        image_description.DepthOrArraySize);
                    clear_synthetic_marker(
                        slot.current_copy_command_list.Get(),
                        offset_cpu_handle(
                            marker_rtv_start,
                            marker_first_rtv + marker_slice,
                            rtv_increment),
                        target_views[marker_view],
                        static_cast<UINT>(image_description.Width),
                        image_description.Height,
                        debug_marker,
                        green,
                        1.6F);
                }
                const auto marker_from_rt = transition_barrier(
                    current_destination,
                    D3D12_RESOURCE_STATE_RENDER_TARGET,
                    D3D12_RESOURCE_STATE_COPY_DEST);
                slot.current_copy_command_list->ResourceBarrier(1, &marker_from_rt);
            }
            const std::array<D3D12_RESOURCE_BARRIER, 2> after_current_copy{
                transition_barrier(
                    current_resource,
                    D3D12_RESOURCE_STATE_COPY_SOURCE,
                    D3D12_RESOURCE_STATE_COMMON),
                transition_barrier(
                    current_destination,
                    D3D12_RESOURCE_STATE_COPY_DEST,
                    release_state),
            };
            slot.current_copy_command_list->ResourceBarrier(
                static_cast<UINT>(after_current_copy.size()),
                after_current_copy.data());
        } else {
            const auto to_common = transition_barrier(
                current_resource, kShaderReadState, D3D12_RESOURCE_STATE_COMMON);
            slot.current_copy_command_list->ResourceBarrier(1, &to_common);
        }
        }
        if (nvidia_gpu_timing_enabled) {
            synthesis->EndQuery(
                nvidia_timestamp_heap.Get(),
                D3D12_QUERY_TYPE_TIMESTAMP,
                slot.timing_query_base + kNvidiaTimestampCompositionEnd);
            synthesis->ResolveQueryData(
                nvidia_timestamp_heap.Get(),
                D3D12_QUERY_TYPE_TIMESTAMP,
                slot.timing_query_base,
                kTimestampCount,
                nvidia_timestamp_readback.Get(),
                static_cast<UINT64>(slot.timing_query_base) *
                    sizeof(std::uint64_t));
        }
        dred_marker(synthesis, "OFXR NVIDIA composition complete");
        slot.ram_gpu.mark(synthesis,3);
        auto* timing_end=slot.aer_early_copy?synthesis:slot.current_copy_command_list.Get();
        slot.ram_gpu.mark(timing_end,4);slot.ram_gpu.resolve(timing_end);
        return S_OK;
    }

    [[nodiscard]] HRESULT record_pair(
        WorkSlot& slot,
        const RollingSource& previous_source,
        const RollingSource& current_source,
        std::span<const D3D12ReprojectionView> target_views,
        std::uint32_t synthetic_destination_index,
        std::uint32_t current_destination_index,
        const std::optional<OverlayPlacement>& debug_marker,
        bool* used_game_motion) noexcept {
        if (used_game_motion == nullptr) return E_POINTER;
        *used_game_motion = false;
        hybrid_guides_used = false;
        if(rife){
            if(target_views.size()!=current_source.view_count || previous_source.view_count!=current_source.view_count)return E_INVALIDARG;
            slot.timing_metadata={};slot.timing_metadata.previous_serial=previous_source.ticket.serial;
            slot.timing_metadata.current_serial=current_source.ticket.serial;slot.timing_metadata.eye_count=1;
            rife_pair={};rife_pair.a=previous_source.resource;rife_pair.b=current_source.resource;
            if((rife_anti_shimmer_mode()>=2 || hybrid_hud_fix_enabled()) && current_source.motion_vectors)rife_pair.guides=current_source.motion_vectors;
            rife_pair.count=current_source.view_count;rife_pair.outputs=std::min<UINT>(synthetic_output_count(),5U);
            for(UINT eye=0;eye<rife_pair.count;++eye){
                rife_pair.av[eye]=previous_source.views[eye];rife_pair.bv[eye]=current_source.views[eye];
            }
            for(UINT output=0;output<rife_pair.outputs;++output){
                rife_pair.out[output]=synthetic_destinations[synthetic_output_destination(output,synthetic_destination_index)].resource;
                rife_pair.fractions[output]=synthetic_output_fraction(output);
                const auto targets=output==0 ? target_views
                    : output==1 ? extra_output->target_views
                    : output==2 ? extra_output->third_views
                    : output==3 ? extra_output->fourth_views
                    : extra_output->fifth_views;
                for(UINT eye=0;eye<rife_pair.count;++eye){
                    const auto& view=targets.empty()?current_source.views[eye]:targets[eye];
                    rife_pair.tv[output][eye]=view;
                    rife_pair.ar[output][eye]=target_to_current_rotation(previous_source.views[eye],view);
                    rife_pair.br[output][eye]=target_to_current_rotation(current_source.views[eye],view);
                }
            }
            auto* source=current_source.resource.Get();
            auto* destination=current_destinations.empty()?nullptr:current_destinations[current_destination_index].resource.Get();
            if(destination!=nullptr){
                const std::array before{transition_barrier(source,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE),transition_barrier(destination,release_state,D3D12_RESOURCE_STATE_COPY_DEST)};
                slot.current_copy_command_list->ResourceBarrier(2,before.data());
                if(!slot.omit_current_write)slot.current_copy_command_list->CopyResource(destination,source);
                const std::array after{transition_barrier(source,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON),transition_barrier(destination,D3D12_RESOURCE_STATE_COPY_DEST,release_state)};
                slot.current_copy_command_list->ResourceBarrier(2,after.data());
            }
            if(slot.rife_fallback_list){
                auto status=slot.rife_fallback_list->Reset(slot.rife_fallback_allocator.Get(),nullptr);
                if(FAILED(status))return status;
                std::swap(slot.command_list,slot.rife_fallback_list);
                status=record_repeated_pair(slot,current_source,
                    {current_source.views.data(),current_source.view_count},target_views,
                    synthetic_destination_index,current_destination_index,debug_marker);
                std::swap(slot.command_list,slot.rife_fallback_list);
                if(FAILED(status))return status;
                status=slot.rife_fallback_list->Close();if(FAILED(status))return status;
            }
            rife_pair.pending=true;*used_game_motion=true; // direct submission, no OFA dispatch
            return S_OK;
        }
        if (native_dlss || generation_mode == D3D12FrameGenerationMode::fsr3) {
            measure_eye_order(slot, previous_source, current_source);
        }
        if (native_dlss) {
            native_pair_generated = false;

            const auto current_views = std::span(current_source.views.data(), current_source.view_count);
            const bool full_coverage = views_cover_resource(current_views,
                static_cast<UINT>(image_description.Width), image_description.Height,
                image_description.DepthOrArraySize);
            // Cropped outputs need B outside the submitted rectangles. Fully
            // covered outputs are written by composition and need no pre-copy.
            auto* b = current_source.resource.Get();
            const auto copy = [&](ID3D12GraphicsCommandList* list, ID3D12Resource* destination) {
                const std::array<D3D12_RESOURCE_BARRIER, 2> before{
                    transition_barrier(b, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
                    transition_barrier(destination, release_state, D3D12_RESOURCE_STATE_COPY_DEST)};
                list->ResourceBarrier(2, before.data());
                list->CopyResource(destination, b);
                const std::array<D3D12_RESOURCE_BARRIER, 2> after{
                    transition_barrier(b, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
                    transition_barrier(destination, D3D12_RESOURCE_STATE_COPY_DEST, release_state)};
                list->ResourceBarrier(2, after.data());
            };
            std::array<D3D12NativeDlssG::Output, 3> outputs{};
            for (UINT output=0; output<synthetic_output_count(); ++output) {
                outputs[output].image = synthetic_destinations[
                    synthetic_output_destination(output, synthetic_destination_index)].resource.Get();
                if (synthetic_camera_turned[output]) {
                    outputs[output].camera_to_current = synthetic_camera_rotations[output];
                }
                if (!full_coverage) copy(slot.command_list.Get(), outputs[output].image);
            }
            const UINT work_slot = static_cast<UINT>(&slot - work_slots.data());
            const HRESULT generated = native_dlss->record(slot.command_list.Get(), work_slot,
                previous_source.resource.Get(), b,
                {previous_source.views.data(), previous_source.view_count},
                {current_source.views.data(), current_source.view_count},
                previous_source.motion_vectors.get(), current_source.motion_vectors.get(),
                {outputs.data(), synthetic_output_count()}, release_state);
            if (FAILED(generated)) {
                slot.eye_order_pending = false; // its list never runs
                return generated;
            }
            native_pair_generated = generated == S_OK;
            if (!native_pair_generated) {
                // A skipped pair never writes the outputs; show the current frame.
                if (full_coverage) for (UINT output = 0; output < synthetic_output_count(); ++output)
                    copy(slot.command_list.Get(), outputs[output].image);
                switch (native_dlss->last_skip()) {
                case D3D12NativeDlssG::Skip::resizing:
                    report_dlss_motion_vector_status(DlssMotionVectorStatus::native_resizing);
                    break;
                case D3D12NativeDlssG::Skip::multi_frame_unsupported:
                    report_dlss_motion_vector_status(DlssMotionVectorStatus::multi_frame_unsupported);
                    break;
                case D3D12NativeDlssG::Skip::feature_unavailable:
                    report_dlss_motion_vector_status(DlssMotionVectorStatus::native_unavailable);
                    break;
                case D3D12NativeDlssG::Skip::evaluate_failed:
                    report_dlss_motion_vector_status(DlssMotionVectorStatus::native_evaluate_failed);
                    break;
                default: {
                    bool missing_depth = false;
                    for (const auto* guides : {previous_source.motion_vectors.get(), current_source.motion_vectors.get()}) {
                        if (!guides) continue;
                        for (UINT eye=0; eye<std::min(guides->eye_count,kDlssMotionVectorEyeCount); ++eye)
                            missing_depth |= guides->eyes[eye] && !guides->eyes[eye]->depth;
                    }
                    report_dlss_motion_vector_status(missing_depth ? DlssMotionVectorStatus::waiting_for_depth :
                        current_source.motion_vectors ? DlssMotionVectorStatus::invalid_input :
                            DlssMotionVectorStatus::waiting_for_dlss);
                    break;
                }
                }
            }
            // A skipped pair generated nothing, so it reports no time.

            // This list is submitted after the synthetic when requested by the
            // presenter. Keeping the real copy out of the synthesis span also
            // makes its timing and completion fence reflect the actual order.
            if (!current_destinations.empty()) {
                copy(slot.current_copy_command_list.Get(), current_destinations[current_destination_index].resource.Get());
            }
            if (slot.synthesis_command_list) {
                const HRESULT closed=slot.synthesis_command_list->Close();
                if (FAILED(closed)) return closed;
            }
            *used_game_motion = true; // execute the direct list, bypass OFA
            return S_OK;
        }
        if (generation_mode == D3D12FrameGenerationMode::fsr3) {
            const HRESULT result = record_fsr_pair(
                slot, previous_source, current_source, target_views,
                synthetic_destination_index, current_destination_index,
                debug_marker);
            if (SUCCEEDED(result)) *used_game_motion = true;
            else slot.eye_order_pending = false; // its list never runs
            return result;
        }
        // UEVR Alternate Framewarp refreshes each eye's guides every other
        // frame, so game-vector pairs would alternate with rejected ones and
        // the accepted vectors span two frames. While that cadence is latched
        // every pair runs on optical flow (half_rate_guide_cadence.hpp).
        if (previous_source.motion_vectors && current_source.motion_vectors) {
            const auto change = guide_cadence.observe(game_guides_reused(previous_source, current_source));
            if (change != HalfRateGuideCadence::Change::none) {
                // 1498: half-rate guide cadence, result 1 entered (game
                // vectors unused) / 0 left, b the current first eye's guide
                // serial, c the previous one's.
                bridge_flight_logger().event(BridgeFlightOperation::luke_afw_stage,
                    change == HalfRateGuideCadence::Change::entered ? 1 : 0, 1498,
                    first_guide_serial(current_source), first_guide_serial(previous_source));
            }
        }
        const bool half_rate_guides = guide_cadence.latched();
        // The hybrid runs this backend's flow below and composes with the
        // game's vectors as well.
        const bool hybrid = nvidia_options.hybrid && !half_rate_guides &&
            valid_game_motion_pair(previous_source, current_source, std::min<UINT>(std::max<UINT>(image_description.DepthOrArraySize, current_source.view_count), kDlssMotionVectorEyeCount)) &&
            current_source.motion_vectors &&
            current_source.motion_vectors->eye_count == target_views.size();
        if (nvidia_options.hybrid) {
            // 1496: Hybrid's guide pair, result = its failure code (0 composed
            // with the game's vectors, 1 no previous, 2 no current guides),
            // b the current first eye's serial, c the previous one's. The
            // first sixteen pairs, every change of code and every 256th.
            const auto code = game_motion_pair_failure_code(previous_source, current_source,
                std::min<UINT>(std::max<UINT>(image_description.DepthOrArraySize, current_source.view_count),
                    kDlssMotionVectorEyeCount));
            static std::atomic<unsigned> records{0};
            static std::atomic<std::uint64_t> last_code{~0ULL};
            const unsigned n = records.fetch_add(1, std::memory_order_relaxed);
            if (n < 16 || last_code.exchange(code, std::memory_order_relaxed) != code || (n & 255U) == 0) {
                bridge_flight_logger().event(BridgeFlightOperation::luke_afw_stage,
                    static_cast<std::int64_t>(code), 1496, first_guide_serial(current_source),
                    first_guide_serial(previous_source));
            }
        }
        if (!hybrid && !half_rate_guides && valid_game_motion_pair(previous_source, current_source, std::min<UINT>(std::max<UINT>(image_description.DepthOrArraySize, current_source.view_count), kDlssMotionVectorEyeCount))) {
            const HRESULT result = record_game_motion_pair(slot, previous_source,
                current_source, target_views, synthetic_destination_index,
                current_destination_index, debug_marker);
            if (SUCCEEDED(result)) {
                *used_game_motion = true;
                return result;
            }
            report_dlss_motion_vector_status(DlssMotionVectorStatus::invalid_input);
        } else if (!hybrid && current_source.motion_vectors) {
            report_dlss_motion_vector_status(half_rate_guides ? DlssMotionVectorStatus::half_rate_guides :
                DlssMotionVectorStatus::temporal_mismatch);
        }
        if (backend == D3D12OpticalFlowBackend::nvidia || native_dlss) {
            const bool nvidia_hybrid = hybrid && !native_dlss;
            const HRESULT result = record_nvidia_pair(
                slot,
                previous_source,
                current_source,
                target_views,
                synthetic_destination_index,
                current_destination_index,
                debug_marker,
                nvidia_hybrid ? current_source.motion_vectors.get() : nullptr);
            // The OFA still runs, so this pair is not reported as the game's
            // vectors alone; its use of them is reported on its own.
            hybrid_guides_used = SUCCEEDED(result) && nvidia_hybrid;
            return result;
        }
        ID3D12Resource* const previous_resource = previous_source.resource.Get();
        ID3D12Resource* const current_resource = current_source.resource.Get();
        ID3D12Resource* const current_destination =
            current_destinations.empty() ? nullptr
                : current_destinations[current_destination_index].resource.Get();
        const DlssMotionVectorSet* const guides = hybrid ? current_source.motion_vectors.get() : nullptr;
        create_source_views(slot, previous_resource, current_resource, DXGI_FORMAT_UNKNOWN, guides ? guides->eye_count : 0);
        if (guides) {
            const HRESULT views = create_game_motion_views(slot, *guides,
                static_cast<UINT>(target_views.size()), target_views);
            if (FAILED(views)) return views;
            // FidelityFX's flow views exist in the first block only; each
            // eye's block needs them for the hybrid composition.
            D3D12_SHADER_RESOURCE_VIEW_DESC flow_view{};
            flow_view.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            flow_view.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            flow_view.Texture2D.MipLevels = 1;
            const D3D12_CPU_DESCRIPTOR_HANDLE cpu_start =
                slot.descriptor_heap->GetCPUDescriptorHandleForHeapStart();
            for (UINT block = 1; block < guides->eye_count; ++block) {
                const UINT base = block * kDescriptorBlockSize;
                flow_view.Format = DXGI_FORMAT_R16G16_SINT;
                for (const UINT offset : {2U, 4U}) {
                    device->CreateShaderResourceView(optical_flow_vector.Get(), &flow_view,
                        offset_cpu_handle(cpu_start, base + offset, descriptor_increment));
                }
                flow_view.Format = DXGI_FORMAT_R32_UINT;
                for (const UINT offset : {3U, 5U}) {
                    device->CreateShaderResourceView(optical_flow_scene_change.Get(), &flow_view,
                        offset_cpu_handle(cpu_start, base + offset, descriptor_increment));
                }
            }
        }

        const std::array<D3D12_RESOURCE_BARRIER, 2> before_synthesis{
            transition_barrier(
                previous_resource,
                D3D12_RESOURCE_STATE_COMMON,
                kShaderReadState),
            transition_barrier(
                current_resource,
                D3D12_RESOURCE_STATE_COMMON,
                kShaderReadState),
        };
        slot.command_list->ResourceBarrier(
            static_cast<UINT>(before_synthesis.size()),
            before_synthesis.data());

        const D3D12_RESOURCE_BARRIER before_pack = transition_barrier(
            packed_color.Get(),
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        slot.command_list->ResourceBarrier(1, &before_pack);

        ID3D12DescriptorHeap* heaps[] = {slot.descriptor_heap.Get()};
        slot.command_list->SetDescriptorHeaps(1, heaps);
        slot.command_list->SetComputeRootSignature(root_signature.Get());
        const D3D12_GPU_DESCRIPTOR_HANDLE gpu_start =
            slot.descriptor_heap->GetGPUDescriptorHandleForHeapStart();
        slot.command_list->SetComputeRootDescriptorTable(0, gpu_start);
        slot.command_list->SetComputeRootDescriptorTable(
            1,
            offset_gpu_handle(
                gpu_start,
                kSrvDescriptorCount,
                descriptor_increment));
        slot.command_list->SetPipelineState(nvidia_options.hybrid ? hybrid_pack_pipeline.Get() : pack_pipeline.Get());

        SynthesisParameters parameters{};
        parameters.synthesis_flags = packed_synthesis_fraction(synthetic_fraction) |
            flow_input_flags(view_format, nvidia_options.input_encoding) |
            (backend == D3D12OpticalFlowBackend::nvidia && nvidia_options.pose_compensated_input ? 4U : 0U);
        parameters.width = static_cast<UINT>(image_description.Width);
        parameters.height = image_description.Height;
        parameters.array_size = image_description.DepthOrArraySize;
        parameters.packed_width = packed_width;
        parameters.packed_height = packed_height;
        parameters.packed_eye_stride = packed_eye_stride;
        parameters.flow_width = flow_width;
        parameters.flow_height = flow_height;
        parameters.flow_block_size = flow_block_size;
        parameters.slice = 0;
        // A against B's own camera; the synthetic's is applied per draw.
        for (UINT view_index = 0;
             view_index < static_cast<UINT>(target_views.size());
             ++view_index) {
            parameters.previous_mappings[view_index] = make_camera_mapping(
                previous_source.views[view_index],
                current_source.views[view_index],
                static_cast<UINT>(image_description.Width),
                image_description.Height);
        }
        const auto view_mappings=parameters.previous_mappings;
        slot.command_list->SetComputeRoot32BitConstants(
            2,
            kSynthesisConstantCount,
            &parameters,
            0);
        slot.command_list->Dispatch(
            (packed_width + 7U) / 8U,
            (packed_height + 7U) / 8U,
            1);
        const D3D12_RESOURCE_BARRIER before_fidelityfx = transition_barrier(
            packed_color.Get(),
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        slot.command_list->ResourceBarrier(1, &before_fidelityfx);

        const FfxResourceStates first_output_state = flow_output_consumed
            ? FFX_RESOURCE_STATE_PIXEL_READ
            : FFX_RESOURCE_STATE_UNORDERED_ACCESS;
        HRESULT result = dispatch_fidelityfx(
            slot.command_list.Get(),
            first_output_state);
        if (FAILED(result)) {
            return result;
        }

        if (!flow_output_consumed) {
            const std::array<D3D12_RESOURCE_BARRIER, 2> before_pixel{
                transition_barrier(
                    optical_flow_vector.Get(),
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
                transition_barrier(
                    optical_flow_scene_change.Get(),
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE),
            };
            slot.command_list->ResourceBarrier(
                static_cast<UINT>(before_pixel.size()),
                before_pixel.data());
        }
        flow_output_consumed = true;

        slot.command_list->SetDescriptorHeaps(1, heaps);
        slot.command_list->SetGraphicsRootSignature(root_signature.Get());
        slot.command_list->SetGraphicsRootDescriptorTable(0, gpu_start);
        slot.command_list->SetGraphicsRootDescriptorTable(
            1,
            offset_gpu_handle(
                gpu_start,
                kSrvDescriptorCount,
                descriptor_increment));
        if(flat_panel)parameters.synthesis_flags|=128U;
        // The guides' motion is read by the hybrid composition.
        ID3D12GraphicsCommandList* draw_commands=slot.command_list.Get();
        const auto motion_barriers = [&](bool to_read) {
            if (guides) guide_motion_barriers(draw_commands, *guides, to_read);
        };
        motion_barriers(true);
        // Hybrid's depth search: keep guide depth in shader-read state whenever
        // guides are bound (no-depth-search shaders still read GameDepth), and
        // clear any stale splat/graze descriptors on this idle slot when off.
        const bool depth_search_on = depth_search_requested();
        release_depth_splat_if_disabled(depth_search_on);
        const bool depth_search = guides && depth_search_on;
        if (guides) guide_depth_barriers(slot.command_list.Get(), *guides, true);
        if (!depth_search) clear_depth_splat_descriptors(slot);
        const DepthSplatPlan depth_splat_plan = depth_search
            ? record_depth_splat(slot, slot.command_list.Get(), *guides, parameters, target_views)
            : DepthSplatPlan{};
        const auto& depth_splat_flags = depth_splat_plan.flags;
        // Hybrid's HUD fix: the still mask, every pair's. Its flags survive
        // each output's reset of the upper bits.
        const UINT hud_fix = guides
            ? record_still_mask(slot, slot.command_list.Get(), *guides, parameters, target_views) : 0U;
        parameters.synthesis_flags |= hud_fix;
        autonomous::MouseMotionSample cursor_mouse{};
        const bool cursor_fix = guides && !flat_panel &&
            record_cursor_track(slot, slot.command_list.Get(), *guides, parameters, target_views,
                previous_resource, current_resource, cursor_mouse);
        // 0.2 V546: the eye order of two streams nothing else tells apart.
        const bool eye_order = guides && record_eye_order(slot, slot.command_list.Get(), *guides, parameters,
            previous_resource, current_resource);
        static_cast<void>(eye_order);
        const bool any_depth_splat = depth_splat_plan.active;
        ID3D12PipelineState* const ffx_optical_only_pipeline = graphics_pipeline.Get();
        ID3D12PipelineState* const ffx_periph_nods_pipeline = guides
            ? hybrid_graphics_pipeline.Get()
            : ffx_optical_only_pipeline;
        ID3D12PipelineState* const ffx_periph_depth_pipeline = guides
            ? hybrid_depth_graphics_pipeline.Get()
            : graphics_pipeline.Get();
        ID3D12PipelineState* const ffx_fov_pipeline = guides
            ? hybrid_foveated_graphics_pipeline.Get()
            : graphics_pipeline.Get();
        ID3D12PipelineState* const ffx_initial_pipeline =
            any_depth_splat ? ffx_periph_depth_pipeline : ffx_periph_nods_pipeline;
        ID3D12PipelineState* active_pipeline = ffx_initial_pipeline;
        slot.command_list->SetPipelineState(active_pipeline);
        slot.command_list->IASetPrimitiveTopology(
            D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        const D3D12_CPU_DESCRIPTOR_HANDLE rtv_start =
            rtv_heap->GetCPUDescriptorHandleForHeapStart();
        for (UINT output = 0; output < synthetic_output_count(); ++output) {
            if(output==1 && slot.optical_first_split) {
                // 0.2 V569 streams S1 before later outputs. Reuse the already
                // allocated B-copy list for S2/S3 and B: no tail allocator,
                // command list, image or heap is added.
                // Other eyes may share a captured guide texture. Leave it in
                // its declared state between independently submitted stages.
                motion_barriers(false);
                if(guides)guide_depth_barriers(draw_commands,*guides,false);
                draw_commands=slot.current_copy_command_list.Get();
                motion_barriers(true);
                if(guides)guide_depth_barriers(draw_commands,*guides,true);
                draw_commands->SetDescriptorHeaps(1,heaps);
                draw_commands->SetGraphicsRootSignature(root_signature.Get());
                draw_commands->SetGraphicsRootDescriptorTable(0,gpu_start);
                draw_commands->SetGraphicsRootDescriptorTable(1,
                    offset_gpu_handle(gpu_start,kSrvDescriptorCount,descriptor_increment));
                active_pipeline = ffx_initial_pipeline;
                draw_commands->SetPipelineState(active_pipeline);
                draw_commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            }
            if (output >= 1U && depth_splat_plan.active) {
                record_depth_splat_output(slot, draw_commands, depth_splat_plan, output);
                draw_commands->SetGraphicsRootSignature(root_signature.Get());
                draw_commands->SetGraphicsRootDescriptorTable(0, gpu_start);
                draw_commands->SetGraphicsRootDescriptorTable(1,
                    offset_gpu_handle(gpu_start, kSrvDescriptorCount, descriptor_increment));
                active_pipeline = nullptr;
                draw_commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            }
            const UINT output_destination = synthetic_output_destination(output, synthetic_destination_index);
            parameters.synthesis_flags = (parameters.synthesis_flags & 0xFFU) |
                packed_synthesis_fraction(synthetic_output_fraction(output));
            const UINT first_rtv = output_destination *
                image_description.DepthOrArraySize;
            synthetic_target_state(draw_commands, output_destination, true);
            for (UINT view_index = 0;
                 view_index < static_cast<UINT>(target_views.size());
                 ++view_index) {
                const UINT slice = resolved_array_slice(
                    target_views[view_index],
                    view_index,
                    target_views.size(),
                    image_description.DepthOrArraySize);
                parameters.slice = slice;
                parameters.view_index = view_index;
                parameters.previous_mappings = view_mappings;
                apply_synthetic_camera(parameters, output, view_index);
                const DlssMotionVectorFrame* view_guide = nullptr;
                ID3D12PipelineState* view_periph_pso = ffx_periph_nods_pipeline;
                ID3D12PipelineState* view_center_pso = ffx_fov_pipeline;
                const std::array<float, 4>* view_fovea_uv = nullptr;
                int view_fovea_eye = -1;
                if (guides) {
                    // As record_game_motion_pair, but with the output
                    // rectangle packed 16 bits a value: the flow keeps its
                    // own constants.
                    const UINT eye = hybrid_guide_eye(*guides, view_index, slice, target_views.size());
                    if (eye >= guides->eye_count) return E_INVALIDARG;
                    const auto& guide = guides->eyes[eye];
                    view_guide = guide.get();
                    const UINT descriptor_base = eye * kDescriptorBlockSize;
                    draw_commands->SetGraphicsRootDescriptorTable(0,
                        offset_gpu_handle(gpu_start, descriptor_base, descriptor_increment));
                    apply_hybrid_guide_constants(parameters, *guide);
                    const UINT eye_splat = eye < kMaxReprojectionViews ? depth_splat_flags[eye] : 0U;
                    parameters.synthesis_flags = (parameters.synthesis_flags &
                        ~(kDepthSplatFlag | kDepthSplatOutputsMask | kDepthSplatInsetFlag | kDepthSplatOutputMask)) |
                        eye_splat;
                    const auto& eye_rect = target_views[view_index].image_rect;
                    const bool has_inset = usable_foveated_inset(*guide);
                    // On high-resolution foveated eyes (>=16 MP/eye, e.g. MSFS 5K-7K),
                    // keep full Depth Search inside the sharp foveated inset (+ margin)
                    // while running the lightweight no-depth shader on the 4 outer
                    // low-res peripheral strips (~85-91% of eye pixels).
                    const bool high_res_foveated_periph = has_inset &&
                        static_cast<std::uint64_t>(eye_rect.width) * eye_rect.height >= 16000000ULL;
                    const bool ofxr_foveated_depth_split = !has_inset && eye_splat != 0U &&
                        eye < kMaxReprojectionViews && slot.fovea_uv_valid[eye];
                    if (guide->foveated_inset_only && has_inset) {
                        // Fovea-only DLSS guides (no peripheral DLSS stream):
                        // outer 4 strips run pure FidelityFX Optical Flow; center
                        // scissor rect runs Hybrid with inset guides + depth splat.
                        view_periph_pso = ffx_optical_only_pipeline;
                        view_center_pso = ffx_fov_pipeline;
                    } else if (ofxr_foveated_depth_split) {
                        view_periph_pso = ffx_periph_nods_pipeline;
                        view_center_pso = ffx_periph_depth_pipeline;
                        view_fovea_uv = &slot.fovea_uv_bounds[eye];
                        view_fovea_eye = slot.fovea_physical_eye[eye];
                    } else {
                        view_periph_pso = (eye_splat != 0U && !high_res_foveated_periph)
                            ? ffx_periph_depth_pipeline : ffx_periph_nods_pipeline;
                    }
                }
                draw_commands->SetGraphicsRoot32BitConstants(
                    2,
                    kSynthesisConstantCount,
                    &parameters,
                    0);
                const D3D12_CPU_DESCRIPTOR_HANDLE rtv = offset_cpu_handle(
                    rtv_start,
                    first_rtv + slice,
                    rtv_increment);
                draw_commands->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
                draw_hybrid_view_with_foveated_scissor(
                    draw_commands,
                    active_pipeline,
                    view_periph_pso,
                    view_center_pso,
                    view_guide,
                    target_views[view_index],
                    output,
                    view_index,
                    view_fovea_uv,
                    view_fovea_eye);
                if (cursor_fix) {
                    record_cursor_apply(slot, draw_commands, active_pipeline, parameters,
                        view_guide, target_views[view_index], view_index, slice, output, cursor_mouse);
                }
                clear_synthetic_marker(draw_commands, rtv, target_views[view_index],
                    static_cast<UINT>(image_description.Width), image_description.Height, debug_marker);
            }
            synthetic_target_state(draw_commands, output_destination, false);
        }

        motion_barriers(false);
        if (guides) guide_depth_barriers(draw_commands, *guides, false);
        if (guides) *used_game_motion = true;
        const std::array<D3D12_RESOURCE_BARRIER, 1> before_current_copy{
            transition_barrier(
                previous_resource,
                kShaderReadState,
                D3D12_RESOURCE_STATE_COMMON),
        };
        draw_commands->ResourceBarrier(
            static_cast<UINT>(before_current_copy.size()),
            before_current_copy.data());
        if (nvidia_gpu_timing_enabled && nvidia_timestamp_heap) {
            // Last mark of the pair's synthesis, before the current copy
            // that is submitted separately. The span therefore covers
            // exactly the work the synthetic frame is waiting on.
            draw_commands->EndQuery(
                nvidia_timestamp_heap.Get(),
                D3D12_QUERY_TYPE_TIMESTAMP,
                slot.timing_query_base + kSpanEnd);
            // Only this path records a resolve of its own; the NVIDIA path
            // resolves on its synthesis list. Without one the span marks
            // never reach the readback buffer at all.
            draw_commands->ResolveQueryData(
                nvidia_timestamp_heap.Get(),
                D3D12_QUERY_TYPE_TIMESTAMP,
                slot.timing_query_base,
                kTimestampCount,
                nvidia_timestamp_readback.Get(),
                static_cast<UINT64>(slot.timing_query_base) *
                    sizeof(std::uint64_t));
        }
        // The copy's own transitions travel with the copy, so the resources
        // are left in their normal states while it waits to be submitted.
        if (current_destination != nullptr) {
            const std::array<D3D12_RESOURCE_BARRIER, 2> before_copy_states{
                transition_barrier(
                    current_resource,
                    kShaderReadState,
                    D3D12_RESOURCE_STATE_COPY_SOURCE),
                transition_barrier(
                    current_destination,
                    release_state,
                    D3D12_RESOURCE_STATE_COPY_DEST),
            };
            slot.current_copy_command_list->ResourceBarrier(
                static_cast<UINT>(before_copy_states.size()),
                before_copy_states.data());
            // Recorded here but submitted only after the synthetic frame has gone
            // to the runtime; see flush_current_copy.
            dred_marker(slot.current_copy_command_list.Get(), "OFXR FidelityFX current copy");
            if(!slot.omit_current_write)slot.current_copy_command_list->CopyResource(
                current_destination,
                current_resource);

            // DIAGNOSTIC. The real frame is otherwise indistinguishable from one
            // that never arrived: the purple marker rides only on the synthetic,
            // so a steady purple square means either "only synthetics are shown"
            // or "both are shown and 45 Hz reads as steady". Green, offset to the
            // right of the purple one, separates those two readings in one look.
            if (debug_marker) {
                constexpr float green[4]{0.0F, 0.9F, 0.2F, 1.0F};
                const auto marker_to_rt = transition_barrier(
                    current_destination,
                    D3D12_RESOURCE_STATE_COPY_DEST,
                    D3D12_RESOURCE_STATE_RENDER_TARGET);
                slot.current_copy_command_list->ResourceBarrier(1, &marker_to_rt);
                const D3D12_CPU_DESCRIPTOR_HANDLE marker_rtv_start =
                    rtv_heap->GetCPUDescriptorHandleForHeapStart();
                const UINT marker_first_rtv = current_rtv_base +
                    current_destination_index * image_description.DepthOrArraySize;
                for (UINT marker_view = 0;
                     marker_view < static_cast<UINT>(target_views.size());
                     ++marker_view) {
                    const UINT marker_slice = resolved_array_slice(
                        target_views[marker_view],
                        marker_view,
                        target_views.size(),
                        image_description.DepthOrArraySize);
                    clear_synthetic_marker(
                        slot.current_copy_command_list.Get(),
                        offset_cpu_handle(
                            marker_rtv_start,
                            marker_first_rtv + marker_slice,
                            rtv_increment),
                        target_views[marker_view],
                        static_cast<UINT>(image_description.Width),
                        image_description.Height,
                        debug_marker,
                        green,
                        1.6F);
                }
                const auto marker_from_rt = transition_barrier(
                    current_destination,
                    D3D12_RESOURCE_STATE_RENDER_TARGET,
                    D3D12_RESOURCE_STATE_COPY_DEST);
                slot.current_copy_command_list->ResourceBarrier(1, &marker_from_rt);
            }
            const std::array<D3D12_RESOURCE_BARRIER, 2> after_current_copy{
                transition_barrier(
                    current_resource,
                    D3D12_RESOURCE_STATE_COPY_SOURCE,
                    D3D12_RESOURCE_STATE_COMMON),
                transition_barrier(
                    current_destination,
                    D3D12_RESOURCE_STATE_COPY_DEST,
                    release_state),
            };
            slot.current_copy_command_list->ResourceBarrier(
                static_cast<UINT>(after_current_copy.size()),
                after_current_copy.data());
        } else {
            const auto to_common = transition_barrier(
                current_resource, kShaderReadState, D3D12_RESOURCE_STATE_COMMON);
            slot.current_copy_command_list->ResourceBarrier(1, &to_common);
        }
        return S_OK;
    }

    [[nodiscard]] HRESULT record_repeated_pair(
        WorkSlot& slot,
        const RollingSource& retained_source,
        // The camera metadata the repeated image arrived with this time.
        std::span<const D3D12ReprojectionView> current_views,
        std::span<const D3D12ReprojectionView> target_views,
        std::uint32_t synthetic_destination_index,
        std::uint32_t current_destination_index,
        const std::optional<OverlayPlacement>& debug_marker) noexcept {
        ID3D12Resource* const source = retained_source.resource.Get();
        ID3D12Resource* const current_destination =
            current_destinations.empty() ? nullptr
                : current_destinations[current_destination_index].resource.Get();
        create_source_views(slot, source, source);

        if (current_destination != nullptr) {
            const std::array<D3D12_RESOURCE_BARRIER, 2> before_current_copy{
                transition_barrier(
                    source,
                    D3D12_RESOURCE_STATE_COMMON,
                    D3D12_RESOURCE_STATE_COPY_SOURCE),
                transition_barrier(
                    current_destination,
                    release_state,
                    D3D12_RESOURCE_STATE_COPY_DEST),
            };
            slot.command_list->ResourceBarrier(
                static_cast<UINT>(before_current_copy.size()),
                before_current_copy.data());
            if(!slot.omit_current_write)slot.command_list->CopyResource(current_destination, source);
            const std::array<D3D12_RESOURCE_BARRIER, 2> before_synthesis{
                transition_barrier(
                    source,
                    D3D12_RESOURCE_STATE_COPY_SOURCE,
                    kShaderReadState),
                transition_barrier(
                    current_destination,
                    D3D12_RESOURCE_STATE_COPY_DEST,
                    release_state),
            };
            slot.command_list->ResourceBarrier(
                static_cast<UINT>(before_synthesis.size()),
                before_synthesis.data());
        } else {
            const auto source_to_read = transition_barrier(
                source, D3D12_RESOURCE_STATE_COMMON, kShaderReadState);
            slot.command_list->ResourceBarrier(1, &source_to_read);
        }

        ID3D12DescriptorHeap* heaps[] = {slot.descriptor_heap.Get()};
        slot.command_list->SetDescriptorHeaps(1, heaps);
        slot.command_list->SetGraphicsRootSignature(root_signature.Get());
        slot.command_list->SetPipelineState(
            backend == D3D12OpticalFlowBackend::nvidia
                ? (nvidia_options.bidirectional
                       ? nvidia_bidirectional_graphics_pipeline.Get()
                       : nvidia_graphics_pipeline.Get())
                : graphics_pipeline.Get());
        slot.command_list->IASetPrimitiveTopology(
            D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

        SynthesisParameters parameters{};
        parameters.synthesis_flags = packed_synthesis_fraction(synthetic_fraction);
        if (backend == D3D12OpticalFlowBackend::nvidia && nvidia_options.pose_compensated_input)
            parameters.synthesis_flags |= 4U;
        parameters.width = static_cast<UINT>(image_description.Width);
        parameters.height = image_description.Height;
        parameters.array_size = image_description.DepthOrArraySize;
        parameters.packed_width = packed_width;
        parameters.packed_height = packed_height;
        parameters.packed_eye_stride = packed_eye_stride;
        parameters.flow_width = flow_width;
        parameters.flow_height = flow_height;
        parameters.flow_block_size = flow_block_size;
        parameters.synthesis_flags |= 1U;
        for (UINT view_index = 0;
             view_index < static_cast<UINT>(target_views.size());
             ++view_index) {
            parameters.previous_mappings[view_index] = make_camera_mapping(
                retained_source.views[view_index],
                current_views[view_index],
                static_cast<UINT>(image_description.Width),
                image_description.Height);
        }
        const auto view_mappings = parameters.previous_mappings;

        const D3D12_GPU_DESCRIPTOR_HANDLE gpu_start =
            slot.descriptor_heap->GetGPUDescriptorHandleForHeapStart();
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv_start =
            rtv_heap->GetCPUDescriptorHandleForHeapStart();
        for (UINT output = 0; output < synthetic_output_count(); ++output) {
            const UINT output_destination = synthetic_output_destination(output, synthetic_destination_index);
            parameters.synthesis_flags = (parameters.synthesis_flags & 0xFFU) |
                packed_synthesis_fraction(synthetic_output_fraction(output));
            const UINT first_rtv = output_destination *
                image_description.DepthOrArraySize;
            synthetic_target_state(slot.command_list.Get(), output_destination, true);
            for (UINT view_index = 0;
                 view_index < static_cast<UINT>(target_views.size());
                 ++view_index) {
                const UINT slice = resolved_array_slice(
                    target_views[view_index],
                    view_index,
                    target_views.size(),
                    image_description.DepthOrArraySize);
                parameters.slice = slice;
                parameters.view_index = view_index;
                parameters.previous_mappings = view_mappings;
                apply_synthetic_camera(parameters, output, view_index);
                const UINT descriptor_base =
                    backend == D3D12OpticalFlowBackend::nvidia
                        ? slice * kDescriptorBlockSize
                        : 0;
                const D3D12_GPU_DESCRIPTOR_HANDLE block = offset_gpu_handle(
                    gpu_start,
                    descriptor_base,
                    descriptor_increment);
                slot.command_list->SetGraphicsRootDescriptorTable(0, block);
                slot.command_list->SetGraphicsRootDescriptorTable(
                    1,
                    offset_gpu_handle(
                        block,
                        kSrvDescriptorCount,
                        descriptor_increment));
                slot.command_list->SetGraphicsRoot32BitConstants(
                    2,
                    kSynthesisConstantCount,
                    &parameters,
                    0);
                const D3D12_CPU_DESCRIPTOR_HANDLE rtv = offset_cpu_handle(
                    rtv_start,
                    first_rtv + slice,
                    rtv_increment);
                slot.command_list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
                set_viewport_and_scissor(
                    slot.command_list.Get(),
                    target_views[view_index].image_rect,
                    static_cast<UINT>(image_description.Width),
                    image_description.Height);
                slot.command_list->DrawInstanced(3, 1, 0, 0);
                clear_synthetic_marker(slot.command_list.Get(), rtv, target_views[view_index],
                    static_cast<UINT>(image_description.Width), image_description.Height, debug_marker);
            }
            synthetic_target_state(slot.command_list.Get(), output_destination, false);
        }

        const D3D12_RESOURCE_BARRIER after_synthesis = transition_barrier(
            source,
            kShaderReadState,
            D3D12_RESOURCE_STATE_COMMON);
        slot.command_list->ResourceBarrier(1, &after_synthesis);
        return S_OK;
    }

    HRESULT generate_rife_batch(RifePair& p,UINT base,RifeDependencyTiming* diagnostic=nullptr) noexcept {
        std::array<D3D12Rife::MotionGuide,2> mv_guides{};
        std::span<const D3D12Rife::MotionGuide> guide_span{};
        std::shared_ptr<const void> guide_owner;
        if((rife_anti_shimmer_mode()>=2 || hybrid_hud_fix_enabled()) && p.guides && p.guides->eye_count!=0){
            bool all_ok=true;
            std::array<std::pair<ID3D12Fence*,std::uint64_t>,2> waits{};
            UINT wait_count=0;
            for(UINT eye=0;eye<p.count;++eye){
                const UINT slice=p.bv[eye].array_slice==UINT_MAX?eye:p.bv[eye].array_slice;
                const UINT guide_eye=hybrid_guide_eye(*p.guides,eye,slice,p.count);
                if(guide_eye>=p.guides->eye_count || !p.guides->eyes[guide_eye] ||
                    !p.guides->eyes[guide_eye]->motion_vectors){all_ok=false;break;}
                const auto& g=*p.guides->eyes[guide_eye];
                if(g.foveated_inset_only || !compatible_game_motion_resource(g,g.motion_vectors.Get())){all_ok=false;break;}
                const D3D12_RESOURCE_DESC gdesc=g.motion_vectors->GetDesc();
                const DXGI_FORMAT fmt=motion_vector_view_format(gdesc.Format);
                if(fmt==DXGI_FORMAT_UNKNOWN || gdesc.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
                    gdesc.MipLevels==0 || g.motion_slice>=gdesc.DepthOrArraySize ||
                    g.motion_width==0 || g.motion_height==0 || g.output_width==0 || g.output_height==0 ||
                    static_cast<std::uint64_t>(g.motion_x)+g.motion_width>gdesc.Width ||
                    static_cast<std::uint64_t>(g.motion_y)+g.motion_height>gdesc.Height){all_ok=false;break;}
                if(g.producer_queue.Get()!=queue.Get()){
                    if(!g.producer_fence || !g.producer_fence_value){all_ok=false;break;}
                    auto found=std::find_if(waits.begin(),waits.begin()+wait_count,[&](const auto& w){
                        return w.first==g.producer_fence.Get();
                    });
                    if(found!=waits.begin()+wait_count)found->second=std::max(found->second,g.producer_fence_value);
                    else waits[wait_count++]={g.producer_fence.Get(),g.producer_fence_value};
                }
                const auto sample_rect=guide_motion_sample_rect(g);
                if(!(sample_rect[2]>0.0F) || !(sample_rect[3]>0.0F)){all_ok=false;break;}
                mv_guides[eye]={
                    g.motion_vectors.Get(),fmt,g.motion_slice,g.resource_state,
                    {static_cast<float>(g.output_x),static_cast<float>(g.output_y),
                     static_cast<float>(g.output_width),static_cast<float>(g.output_height)},
                    sample_rect,
                    {g.scale_x*static_cast<float>(g.output_width)/sample_rect[2],
                     g.scale_y*static_cast<float>(g.output_height)/sample_rect[3]},
                    g.jittered?std::array<float,2>{g.jitter_x-g.previous_jitter_x,g.jitter_y-g.previous_jitter_y}
                              :std::array<float,2>{}
                };
            }
            if(all_ok){
                for(UINT i=0;i<wait_count;++i){
                    if(FAILED(queue->Wait(waits[i].first,waits[i].second))){all_ok=false;break;}
                }
            }
            if(all_ok){
                guide_span={mv_guides.data(),p.count};
                guide_owner=p.guides;
                report_dlss_motion_vector_use();
            }
        }
        if(p.outputs>1){
            std::array<D3D12Rife::Output,5> outputs;
            for(UINT i=0;i<p.outputs;++i)outputs[i]={p.out[i].Get(),{p.tv[i].data(),p.count},
                {p.ar[i].data(),p.count},{p.br[i].data(),p.count},p.fractions[i],
                {nvidia_gpu_timing_enabled?nvidia_timestamp_heap.Get():nullptr,nvidia_timestamp_readback.Get(),base,i==0,i+1==p.outputs,i==0&&diagnostic?diagnostic->queries():nullptr}};
            return rife->generate_batch(p.a.Get(),p.b.Get(),{p.av.data(),p.count},{p.bv.data(),p.count},
                {outputs.data(),p.outputs},release_state,
                nvidia_options.rife_async?D3D12Rife::Completion::queue_ordered:D3D12Rife::Completion::wait,
                guide_span,std::move(guide_owner));
        }
        for(UINT output=0;output<p.outputs;++output){
            const auto result=rife->generate(p.a.Get(),p.b.Get(),p.out[output].Get(),
                {p.av.data(),p.count},{p.bv.data(),p.count},{p.tv[output].data(),p.count},
                {p.ar[output].data(),p.count},{p.br[output].data(),p.count},release_state,p.fractions[output],
                {nvidia_gpu_timing_enabled?nvidia_timestamp_heap.Get():nullptr,nvidia_timestamp_readback.Get(),base,output==0,output+1==p.outputs,output==0 && diagnostic?diagnostic->queries():nullptr},
                nvidia_options.rife_async?D3D12Rife::Completion::queue_ordered:D3D12Rife::Completion::wait,
                guide_span,guide_owner);
            if(FAILED(result))return result;
        }
        return S_OK;
    }
    void stop_rife_work() noexcept {
        {std::scoped_lock lock(rife_work_mutex);rife_stopping=true;}
        rife_work_changed.notify_all();
        if(rife_thread.joinable())rife_thread.join();
    }
    void run_rife_work() noexcept {
        for(;;){
            RifeWork job;
            {
                std::unique_lock lock(rife_work_mutex);
                rife_work_changed.wait(lock,[&]{return rife_stopping || !rife_work.empty();});
                if(rife_work.empty()){if(rife_stopping)return;continue;}
                job=std::move(rife_work.front());rife_work.pop_front();
            }
            const auto token=bridge_flight_logger().begin(BridgeFlightOperation::rife_worker,job.serial,job.value);
            RifeDependencyTiming* diagnostic=nullptr;
            if(rife_dependency_timing)rife_dependency_timing->poll(fence.Get(),queue.Get());
            if(job.pair.pending && bridge_flight_logger().enabled()) {
                if(!rife_dependency_timing)rife_dependency_timing.reset(new(std::nothrow) RifeDependencyTiming());
                if(rife_dependency_timing && rife_dependency_timing->begin(device.Get(),true,job.serial,job.value))
                    diagnostic=rife_dependency_timing.get();
            }
            if(diagnostic)diagnostic->marker(queue.Get(),0);
            HRESULT result=S_OK;
            unsigned dependency_index=0;
            for(const auto& input:job.inputs.dependencies){
                if(diagnostic)bridge_flight_logger().event(BridgeFlightOperation::gpu_fence_snapshot,
                    86710+dependency_index,reinterpret_cast<std::uintptr_t>(input.fence.Get()),input.value,
                    input.fence?input.fence->GetCompletedValue():0);
                if(input.fence && input.value && SUCCEEDED(result))result=queue->Wait(input.fence.Get(),input.value);
                ++dependency_index;
                if(diagnostic && dependency_index<=2)diagnostic->marker(queue.Get(),dependency_index);
            }
            for(const auto& wait:job.guide_waits){
                if(wait.first && wait.second && SUCCEEDED(result))result=queue->Wait(wait.first.Get(),wait.second);
            }
            if(diagnostic)diagnostic->marker(queue.Get(),3); // both acquire/reuse proofs
            if(SUCCEEDED(result) && job.commands_before_rife && job.commands){
                ID3D12CommandList* pre[]{job.commands.Get()};queue->ExecuteCommandLists(1,pre);
                two_frame_capture_submission(queue.Get(),1,pre);
            }
            if(SUCCEEDED(result) && job.pair.pending){
                result=rife_error.load(std::memory_order_acquire);
                if(SUCCEEDED(result)){
                    result=generate_rife_batch(job.pair,job.timing_base,diagnostic);
                }
            }
            if(diagnostic)diagnostic->finish(queue.Get(),job.value,SUCCEEDED(result));
            const auto generated=result;
            if(FAILED(result)){
                if(result!=E_PENDING)rife_error.store(result,std::memory_order_release);
                job.result->skip=result==E_PENDING?6:5;job.result->detail=static_cast<UINT>(result);
            }
            // A healthy-queue worker refusal still transports a correct real
            // image. Its pre-recorded fallback reprojects B into S's camera;
            // it is explicitly not counted as new synthetic content.
            if(SUCCEEDED(device->GetDeviceRemovedReason())){
                if(FAILED(result) && job.fallback){
                    ID3D12CommandList* lists[]{job.fallback.Get()};queue->ExecuteCommandLists(1,lists);
                    two_frame_capture_submission(queue.Get(),1,lists);
                } else if(!job.commands_before_rife && job.commands){
                    ID3D12CommandList* lists[]{job.commands.Get()};queue->ExecuteCommandLists(1,lists);
                    two_frame_capture_submission(queue.Get(),1,lists);
                }
                if(job.copy && !(nvidia_options.ofr&&FAILED(generated))){ID3D12CommandList* copies[]{job.copy.Get()};queue->ExecuteCommandLists(1,copies);}
                job.result->mask.store(SUCCEEDED(generated)?((1U<<job.result->outputs)-1U):0U,std::memory_order_release);
                result=queue->Signal(fence.Get(),job.value);
                if(FAILED(result))rife_error.store(result,std::memory_order_release);
            }else{
                result=device->GetDeviceRemovedReason();rife_error.store(result,std::memory_order_release);
                job.result->mask.store(0,std::memory_order_release);
            }
            bridge_flight_logger().end(token,BridgeFlightOperation::rife_worker,
                FAILED(generated)?generated:result,job.serial,job.value);
        }
    }
    HRESULT queue_rife_work(WorkSlot& slot,RollingSource* next,bool copy,
        std::uint64_t* output_value) noexcept {
        try{
            const auto failure=rife_error.load(std::memory_order_acquire);
            if(FAILED(failure))return failure;
            RifeWork job;job.pair=std::move(rife_pair);rife_pair={};
            const auto& first=previous.active()?previous:*next;
            job.inputs=submission_inputs(first,previous.active()&&next->active()?next:nullptr);
            job.guide_composer_inputs=slot.guide_composer_inputs;
            job.guide_waits=std::move(slot.rife_guide_waits);
            job.commands_before_rife=slot.rife_commands_before_generate;
            job.sources={previous.resource,next->resource};
            job.commands=slot.command_list;
            if(copy)job.copy=slot.current_copy_command_list;
            if(job.pair.pending)job.fallback=slot.rife_fallback_list;
            job.result=std::make_shared<D3D12NativeFrameResult>();job.result->outputs=job.pair.pending?job.pair.outputs:synthetic_output_count();
            job.value=next_fence_value;job.serial=next->active()?next->ticket.serial:previous.ticket.serial;
            job.fraction=synthetic_fraction;job.timing_base=slot.timing_query_base;
            std::unique_lock lock(rife_work_mutex);
            if(rife_stopping)return E_ABORT;
            if(rife_work.size()>=work_slots.size())return HRESULT_FROM_WIN32(ERROR_BUSY);
            auto result=job.result;const bool timed=job.pair.pending;
            rife_work.push_back(std::move(job));
            const auto value=next_fence_value++;
            slot.rife_result=std::move(result);slot.fence_value=value;
            slot.timing_pending=nvidia_gpu_timing_enabled && timed;
            last_synthetic_fence_value=value;last_submitted_fence_value=value;*output_value=value;
            lock.unlock();rife_work_changed.notify_one();
            return S_OK;
        }catch(...){return E_FAIL;}
    }

    // Submits the recorded work. The current output's copy is closed either
    // way, but with defer_current_copy it is held back for flush_current_copy
    // to submit once the synthetic frame has reached the runtime. Two fence
    // values are reserved in that case: the first is signalled here and marks
    // the synthetic's pixels done, the second is what the copy will signal and
    // is what the slot, the destination and the history lease are tracked
    // against, so none of them come free until the copy has actually run.
    [[nodiscard]] HRESULT execute_and_signal(
        WorkSlot& slot,
        std::uint32_t slot_index,
        RollingSource* newly_acquired,
        std::uint64_t* output_fence_value,
        bool defer_current_copy) noexcept {
        if (newly_acquired == nullptr || output_fence_value == nullptr ||
            slot.current_copy_command_list == nullptr ||
            next_fence_value == 0 ||
            next_fence_value >=
                std::numeric_limits<std::uint64_t>::max() - 1U) {
            synthesis_enabled = false;
            return E_FAIL;
        }

        bool rife_generated=rife_pair.pending;
        bool rife_preparing=false;
        bool pre_executed_commands=false;
        if(rife && !nvidia_options.rife_async && rife_pair.pending){
            if(slot.rife_commands_before_generate){
                const HRESULT pre_close=slot.command_list->Close();
                if(FAILED(pre_close)){synthesis_enabled=false;return pre_close;}
                ID3D12CommandList* pre[]{slot.command_list.Get()};
                queue->ExecuteCommandLists(1,pre);
                two_frame_capture_submission(queue.Get(),1,pre);
                completion_unknown=true;
                pre_executed_commands=true;
            }
            rife_pair.pending=false;
            auto& p=rife_pair;const auto generated=generate_rife_batch(p,slot.timing_query_base);
            p={};
            if(generated==E_PENDING){
                rife_preparing=true;rife_generated=false;
                slot.rife_result=std::make_shared<D3D12NativeFrameResult>();
                slot.rife_result->outputs=synthetic_output_count();slot.rife_result->skip=6;
                slot.rife_result->detail=static_cast<UINT>(E_PENDING);slot.rife_result->mask.store(0,std::memory_order_release);
            }else if(FAILED(generated)){
                // A failed native signal is not proof that the pack stopped
                // reading the history. Keep both leases until queue drain.
                synthesis_enabled=false;untracked_source=std::move(*newly_acquired);return generated;
            }
        }
        HRESULT result = pre_executed_commands ? S_OK : slot.command_list->Close();
        if (FAILED(result)) {
            if (generation_mode == D3D12FrameGenerationMode::fsr3) {
                bridge_flight_logger().event(
                    BridgeFlightOperation::fsr_submit_stage,
                    result, 40, last_submitted_fence_value,
                    next_fence_value);
                // The failed list was never submitted and its allocator had
                // already passed the per-slot retirement gate. Replace the
                // poisoned recording object, latch a full FSR context reset,
                // and surface recoverable backpressure so continuity primes
                // again instead of permanently disabling frame generation.
                const HRESULT rejected_close = result;
                if (recording_uses_fsr_context) {
                    fsr_context_reset_pending[active_fsr_domain] = true;
                }
                slot.command_list.Reset();
                result = slot.allocator->Reset();
                if (SUCCEEDED(result)) {
                    result = device->CreateCommandList(
                        queue->GetDesc().NodeMask,
                        D3D12_COMMAND_LIST_TYPE_DIRECT,
                        slot.allocator.Get(),
                        nullptr,
                        IID_PPV_ARGS(slot.command_list.GetAddressOf()));
                }
                if (SUCCEEDED(result)) {
                    result = slot.command_list->Close();
                }
                bridge_flight_logger().event(
                    BridgeFlightOperation::fsr_recovery,
                    result,
                    3,
                    static_cast<std::uint64_t>(
                        static_cast<std::uint32_t>(rejected_close)),
                    last_submitted_fence_value);
                if (SUCCEEDED(result)) {
                    return DXGI_ERROR_WAS_STILL_DRAWING;
                }
            }
            synthesis_enabled = false;
            return result;
        }
        result = slot.current_copy_command_list->Close();
        if (FAILED(result)) {
            synthesis_enabled = false;
            return result;
        }
        if(rife && nvidia_options.rife_async)return queue_rife_work(slot,newly_acquired,true,output_fence_value);
        if(rife_preparing){
            ID3D12CommandList* lists[] = {slot.rife_fallback_list.Get()};
            queue->ExecuteCommandLists(1, lists);
            two_frame_capture_submission(queue.Get(), 1, lists);
            completion_unknown = true;
        } else if(!pre_executed_commands){
            ID3D12CommandList* lists[] = {slot.command_list.Get()};
            queue->ExecuteCommandLists(1, lists);
            two_frame_capture_submission(queue.Get(), 1, lists);
            completion_unknown = true;
        }

        std::uint64_t value = 0;
        if (defer_current_copy) {
            // Signal the synthetic first: its pixels exist now, and it goes
            // to the runtime a display period before the current frame.
            const std::uint64_t synthetic_value = next_fence_value;
            HRESULT signal_result =
                queue->Signal(fence.Get(), synthetic_value);
            if (FAILED(signal_result)) {
                synthesis_enabled = false;
                untracked_source = std::move(*newly_acquired);
                return signal_result;
            }
            ++next_fence_value;
            last_synthetic_fence_value = synthetic_value;
            value = next_fence_value;
            ++next_fence_value;
            pending_copy_slot = slot_index;
            pending_copy_fence_value = value;
        } else {
            if(slot.separate_synthetic_ready) {
                const auto synthetic_value=next_fence_value++;
                const auto signaled=queue->Signal(fence.Get(),synthetic_value);
                if(FAILED(signaled)) {
                    synthesis_enabled=false;untracked_source=std::move(*newly_acquired);return signaled;
                }
                last_synthetic_fence_value=synthetic_value;
            }
            ID3D12CommandList* copy_lists[] = {
                slot.current_copy_command_list.Get()};
            queue->ExecuteCommandLists(1, copy_lists);
            value = next_fence_value;
            ++next_fence_value;
            if(!slot.separate_synthetic_ready)last_synthetic_fence_value = value;
            HRESULT signal_result = queue->Signal(fence.Get(), value);
            if (FAILED(signal_result)) {
                synthesis_enabled = false;
                untracked_source = std::move(*newly_acquired);
                return signal_result;
            }
        }

        completion_unknown = false;
        slot.fence_value = value;
        // Both backends now write timestamps, so both must mark the slot as
        // having a resolve waiting to be read back.
        slot.timing_pending = nvidia_gpu_timing_enabled && (!rife || rife_generated);
        last_submitted_fence_value = value;
        *output_fence_value = value;
        return S_OK;
    }

    // Submits a copy left pending by execute_and_signal and signals the value
    // the rest of the pipeline is already tracking against it.
    [[nodiscard]] HRESULT flush_pending_copy() noexcept {
        if (pending_copy_slot == kNoPendingCopy) {
            return S_OK;
        }
        if (pending_copy_slot >= work_slots.size() || !synthesis_enabled) {
            pending_copy_slot = kNoPendingCopy;
            return E_FAIL;
        }
        WorkSlot& slot = work_slots[pending_copy_slot];
        const std::uint64_t value = pending_copy_fence_value;
        pending_copy_slot = kNoPendingCopy;
        ID3D12CommandList* copy_lists[] = {
            slot.current_copy_command_list.Get()};
        queue->ExecuteCommandLists(1, copy_lists);
        const HRESULT result = queue->Signal(fence.Get(), value);
        if (FAILED(result)) {
            synthesis_enabled = false;
        } else slot.cancel_history={};
        return result;
    }

    // Abandon only an unsubmitted tail. Advance its retirement fence after S1
    // on the same queue, and disable this engine so unwritten outputs cannot
    // be reused as valid history or published. Allocator/source ownership still
    // retires through the existing full fence; no CPU or GPU idle wait is added.
    [[nodiscard]] HRESULT discard_pending_copy() noexcept {
        if(pending_copy_slot==kNoPendingCopy)return S_OK;
        const auto index=pending_copy_slot;
        const auto value=pending_copy_fence_value;
        pending_copy_slot=kNoPendingCopy;
        synthesis_enabled=false;
        if(index>=work_slots.size())return E_UNEXPECTED;
        auto& slot=work_slots[index];
        slot.timing_pending=false;
        if(!slot.optical_first_split || !slot.cancel_history[0] || !slot.cancel_history[1])return E_UNEXPECTED;
        // The discarded tail normally restores both history images. Record
        // only those barriers into its unused allocator/list; never touch S2/B.
        HRESULT result=slot.current_copy_allocator->Reset();
        if(SUCCEEDED(result))result=slot.current_copy_command_list->Reset(slot.current_copy_allocator.Get(),nullptr);
        if(FAILED(result))return result;
        std::array<D3D12_RESOURCE_BARRIER,2> restore;
        for(unsigned i=0;i<restore.size();++i)restore[i]=transition_barrier(
            slot.cancel_history[i].Get(),kShaderReadState,D3D12_RESOURCE_STATE_COMMON);
        slot.current_copy_command_list->ResourceBarrier(static_cast<UINT>(restore.size()),restore.data());
        result=slot.current_copy_command_list->Close();
        if(FAILED(result))return result;
        ID3D12CommandList* cleanup[]={slot.current_copy_command_list.Get()};
        queue->ExecuteCommandLists(1,cleanup);
        result=queue->Signal(fence.Get(),value);
        if(SUCCEEDED(result))slot.cancel_history={};
        return result;
    }

    [[nodiscard]] HRESULT execute_nvidia_and_signal(
        WorkSlot& slot,
        std::uint32_t slot_index,
        RollingSource* newly_acquired,
        std::uint64_t* output_fence_value,
        bool defer_current_copy) noexcept {
        if (newly_acquired == nullptr || output_fence_value == nullptr ||
            slot.synthesis_command_list == nullptr ||
            slot.current_copy_command_list == nullptr ||
            next_fence_value == 0 ||
            next_fence_value >=
                std::numeric_limits<std::uint64_t>::max() - 1U ||
            next_nvidia_fence_value == 0 ||
            next_nvidia_fence_value >
                std::numeric_limits<std::uint64_t>::max() -
                    image_description.DepthOrArraySize) {
            synthesis_enabled = false;
            return E_FAIL;
        }

        HRESULT result = slot.command_list->Close();
        if (FAILED(result)) {
            synthesis_enabled = false;
            return result;
        }
        result = slot.synthesis_command_list->Close();
        if (FAILED(result)) {
            synthesis_enabled = false;
            return result;
        }
        result = slot.aer_early_copy ? S_OK : slot.current_copy_command_list->Close();
        if (FAILED(result)) {
            synthesis_enabled = false;
            return result;
        }
        // Each WorkSlot owns its own registered OFA input/flow/cost buffers and
        // acquire_work_slot() already retired slot.fence_value before reuse, so
        // packing this slot does not need to wait on a different slot's in-flight
        // OFA work. Wait only once for initial resource registration.
        if (slot.nvidia_registration_fence_value != 0) {
            result = queue->Wait(
                nvidia_fence.Get(), slot.nvidia_registration_fence_value);
            if (FAILED(result)) {
                synthesis_enabled = false;
                return result;
            }
            slot.nvidia_registration_fence_value = 0;
        }

        ID3D12CommandList* pack_lists[] = {slot.command_list.Get()};
        if (slot.ram_pair) slot.ram_gpu.submitted(slot.ram_source_identity,slot.ram_source_serial);
        queue->ExecuteCommandLists(1, pack_lists);
        completion_unknown = true;

        const std::uint64_t pack_ready_value = next_fence_value;
        result = queue->Signal(fence.Get(), pack_ready_value);
        if (FAILED(result)) {
            synthesis_enabled = false;
            untracked_source = std::move(*newly_acquired);
            return result;
        }
        ++next_fence_value;

        if (nvidia_gpu_timing_enabled) {
            result = slot.timing_marker_allocator->Reset();
            if (FAILED(result)) {
                synthesis_enabled = false;
                untracked_source = std::move(*newly_acquired);
                return result;
            }
            result = slot.timing_marker_command_list->Reset(
                slot.timing_marker_allocator.Get(),
                nullptr);
            if (FAILED(result)) {
                synthesis_enabled = false;
                untracked_source = std::move(*newly_acquired);
                return result;
            }
            slot.timing_marker_command_list->EndQuery(
                nvidia_timestamp_heap.Get(),
                D3D12_QUERY_TYPE_TIMESTAMP,
                slot.timing_query_base + kNvidiaTimestampEye0End);
            result = slot.timing_marker_command_list->Close();
            if (FAILED(result)) {
                synthesis_enabled = false;
                untracked_source = std::move(*newly_acquired);
                return result;
            }
        }

        const bool split_eye_fences = !nvidia_gpu_timing_enabled &&
            nvidia_context_count > 1;
        std::array<std::uint64_t, kMaxReprojectionViews> eye_fence_values{};
        std::uint64_t preceding_eye_value = 0;
        std::uint64_t eye0_fence_value = 0;
        for (UINT eye_index = 0;
             eye_index < image_description.DepthOrArraySize;
             ++eye_index) {
            NvidiaEyeResources& eye = slot.nvidia_eyes[eye_index];
            std::array<NV_OF_FENCE_POINT, 2> input_fence_points{};
            input_fence_points[0].fence = fence.Get();
            input_fence_points[0].value = pack_ready_value;
            UINT input_fence_count = 1;
            // Only serialize Eye 1 behind Eye 0 when per-eye GPU timing markers
            // are enabled; normal gameplay uses per-eye completion fences so
            // Eye 1 can start without a cross-queue fence stall on Eye 0.
            if (!split_eye_fences && preceding_eye_value != 0) {
                input_fence_points[input_fence_count].fence =
                    nvidia_fence.Get();
                input_fence_points[input_fence_count].value =
                    preceding_eye_value;
                ++input_fence_count;
            }

            NV_OF_EXECUTE_INPUT_PARAMS_D3D12 input{};
            input.inputFrame = eye.current_input_handle;
            input.referenceFrame = eye.previous_input_handle;
            input.disableTemporalHints = NV_OF_TRUE;
            input.numFencePoints = input_fence_count;
            input.fencePoint = input_fence_points.data();

            const bool use_eye_fence = split_eye_fences && eye_index > 0 &&
                nvidia_eye_fences[eye_index] != nullptr;
            ID3D12Fence* const eye_fence = use_eye_fence
                ? nvidia_eye_fences[eye_index].Get()
                : nvidia_fence.Get();
            const std::uint64_t signal_value = use_eye_fence
                ? next_nvidia_eye_fence_values[eye_index]
                : next_nvidia_fence_value;
            if (signal_value == 0 ||
                signal_value >= std::numeric_limits<std::uint64_t>::max()) {
                synthesis_enabled = false;
                untracked_source = std::move(*newly_acquired);
                return E_FAIL;
            }

            NV_OF_FENCE_POINT output_fence_point{};
            output_fence_point.fence = eye_fence;
            output_fence_point.value = signal_value;
            NV_OF_EXECUTE_OUTPUT_PARAMS_D3D12 output{};
            output.outputBuffer = eye.flow_handle;
            output.outputCostBuffer = eye.cost_handle;
            if (nvidia_options.bidirectional) {
                output.bwdOutputBuffer = eye.backward_flow_handle;
                output.bwdOutputCostBuffer = eye.backward_cost_handle;
            }
            output.fencePoint = &output_fence_point;
            result = nvidia_result(nvidia_api.nvOFExecuteD3D12(
                nvidia_contexts[eye_index < nvidia_context_count ? eye_index : 0U],
                &input,
                &output));
            if (FAILED(result)) {
                synthesis_enabled = false;
                untracked_source = std::move(*newly_acquired);
                return result;
            }
            eye_fence_values[eye_index] = signal_value;
            if (use_eye_fence) {
                last_nvidia_eye_fence_values[eye_index] = signal_value;
                ++next_nvidia_eye_fence_values[eye_index];
            } else {
                preceding_eye_value = signal_value;
                if (eye_index == 0) {
                    eye0_fence_value = signal_value;
                    if (nvidia_gpu_timing_enabled) {
                        result = queue->Wait(
                            nvidia_fence.Get(), eye0_fence_value);
                        if (FAILED(result)) {
                            synthesis_enabled = false;
                            untracked_source = std::move(*newly_acquired);
                            return result;
                        }
                        ID3D12CommandList* timing_lists[] = {
                            slot.timing_marker_command_list.Get()};
                        queue->ExecuteCommandLists(1, timing_lists);
                    }
                }
                last_nvidia_fence_value = signal_value;
                ++next_nvidia_fence_value;
            }
        }
        if (split_eye_fences) {
            for (UINT eye_index = 0;
                 eye_index < nvidia_context_count;
                 ++eye_index) {
                ID3D12Fence* const wait_fence =
                    (eye_index > 0 && nvidia_eye_fences[eye_index] != nullptr)
                        ? nvidia_eye_fences[eye_index].Get()
                        : nvidia_fence.Get();
                result = queue->Wait(wait_fence, eye_fence_values[eye_index]);
                if (FAILED(result)) {
                    synthesis_enabled = false;
                    untracked_source = std::move(*newly_acquired);
                    return result;
                }
            }
        } else {
            result = queue->Wait(nvidia_fence.Get(), last_nvidia_fence_value);
            if (FAILED(result)) {
                synthesis_enabled = false;
                untracked_source = std::move(*newly_acquired);
                return result;
            }
        }
        ID3D12CommandList* synthesis_lists[] = {
            slot.synthesis_command_list.Get()};
        queue->ExecuteCommandLists(1, synthesis_lists);
        two_frame_capture_submission(queue.Get(), 1, synthesis_lists);

        // The synthetic's pixels exist once this signals. The current copy
        // is held back so it is not queued ahead of the synthetic frame.
        std::uint64_t completion_value = 0;
        if (defer_current_copy) {
            // Signal the synthetic first: its pixels exist now, and it goes
            // to the runtime a display period before the current frame.
            const std::uint64_t synthetic_value = next_fence_value;
            HRESULT signal_result =
                queue->Signal(fence.Get(), synthetic_value);
            if (FAILED(signal_result)) {
                synthesis_enabled = false;
                untracked_source = std::move(*newly_acquired);
                return signal_result;
            }
            ++next_fence_value;
            last_synthetic_fence_value = synthetic_value;
            completion_value = next_fence_value;
            ++next_fence_value;
            pending_copy_slot = slot_index;
            pending_copy_fence_value = completion_value;
        } else {
            if(slot.separate_synthetic_ready) {
                const auto synthetic_value=next_fence_value++;
                const auto signaled=queue->Signal(fence.Get(),synthetic_value);
                if(FAILED(signaled)) {
                    synthesis_enabled=false;untracked_source=std::move(*newly_acquired);return signaled;
                }
                last_synthetic_fence_value=synthetic_value;
            }
            ID3D12CommandList* copy_lists[] = {
                slot.current_copy_command_list.Get()};
            if(!slot.aer_early_copy)queue->ExecuteCommandLists(1, copy_lists);
            completion_value = next_fence_value;
            ++next_fence_value;
            if(!slot.separate_synthetic_ready)
                last_synthetic_fence_value = slot.aer_early_copy?slot.aer_first_fence:completion_value;
            HRESULT signal_result = queue->Signal(fence.Get(), completion_value);
            if (FAILED(signal_result)) {
                synthesis_enabled = false;
                untracked_source = std::move(*newly_acquired);
                return signal_result;
            }
        }

        completion_unknown = false;
        slot.fence_value = completion_value;
        slot.timing_pending = nvidia_gpu_timing_enabled;
        last_submitted_fence_value = completion_value;
        *output_fence_value = completion_value;
        return S_OK;
    }

    [[nodiscard]] HRESULT submit_copy(
        const D3D12HistoryCaptureTicket& current,
        std::span<const D3D12ReprojectionView> current_source_views,
        std::uint32_t current_destination_index,
        D3D12FrameSynthesisTicket* output_ticket,
        bool preserve_temporal_anchor) noexcept {
        rife_pair={};
        if (output_ticket == nullptr) {
            return E_POINTER;
        }
        *output_ticket = {};
        if (!synthesis_enabled || (previous.active() && !preserve_temporal_anchor) ||
            (preserve_temporal_anchor && generation_mode != D3D12FrameGenerationMode::ofxr) || untracked_source.active() ||
            current.serial == 0 || current.fence_value == 0 ||
            !valid_view_layout(
                current_source_views,
                static_cast<UINT>(image_description.Width),
                image_description.Height,
                image_description.DepthOrArraySize) ||
            (!current_destinations.empty() &&
             current_destination_index >= current_destinations.size())) {
            return E_INVALIDARG;
        }
        const bool independent_rife_copy = rife && nvidia_options.rife_async;
        if (independent_rife_copy && pending_copy_slot != kNoPendingCopy) {
            return HRESULT_FROM_WIN32(ERROR_BUSY);
        }
        HRESULT result = S_OK;
        if (!independent_rife_copy) {
            static_cast<void>(flush_pending_copy());
            result = submission_available();
            if (FAILED(result)) {
                return result;
            }
        }
        if (!current_destinations.empty()) {
            result = destination_available(current_destinations[current_destination_index]);
            if (FAILED(result)) {
                return result;
            }
        }
        std::uint32_t work_slot_index = 0;
        result = acquire_work_slot(&work_slot_index);
        if (FAILED(result)) {
            return result;
        }

        RollingSource next{};
        result = acquire_source(current, current_source_views, &next);
        if (FAILED(result)) {
            return result;
        }
        const auto cancel_next = [this, &next]() noexcept {
            history->cancel_consumer(next.lease);
            next.clear();
        };
        ID3D12Resource* const destination =
            current_destinations.empty() ? nullptr
                : current_destinations[current_destination_index].resource.Get();
        if (destination != nullptr && next.resource.Get() == destination) {
            cancel_next();
            return E_INVALIDARG;
        }

        // Transport owns only the ordinary copy list. In particular it does
        // not reset/record the optical-flow pack, synthesis or deferred-copy
        // lists, and its behavior cannot depend on the selected backend.
        WorkSlot& slot = work_slots[work_slot_index];
        slot.ram_gpu.harvest();
        slot.ram_pair = false;
        slot.timing_pending = false;
        recording_uses_fsr_context = false;
        result = slot.allocator->Reset();
        if (SUCCEEDED(result)) {
            result = slot.command_list->Reset(slot.allocator.Get(), nullptr);
        }
        if (FAILED(result)) {
            synthesis_enabled = false;
            cancel_next();
            return result;
        }
        if (destination != nullptr) {
            const std::array<D3D12_RESOURCE_BARRIER, 2> before_copy{
                transition_barrier(next.resource.Get(),
                    D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
                transition_barrier(destination, release_state,
                    D3D12_RESOURCE_STATE_COPY_DEST),
            };
            slot.command_list->ResourceBarrier(
                static_cast<UINT>(before_copy.size()), before_copy.data());
            slot.command_list->CopyResource(destination, next.resource.Get());
            const std::array<D3D12_RESOURCE_BARRIER, 2> after_copy{
                transition_barrier(next.resource.Get(),
                    D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON),
                transition_barrier(destination, D3D12_RESOURCE_STATE_COPY_DEST,
                    release_state),
            };
            slot.command_list->ResourceBarrier(
                static_cast<UINT>(after_copy.size()), after_copy.data());
        }
        result = slot.command_list->Close();
        if (FAILED(result)) {
            synthesis_enabled = false;
            cancel_next();
            return result;
        }
        if (next_fence_value == 0 ||
            next_fence_value >= std::numeric_limits<std::uint64_t>::max() - 1U) {
            synthesis_enabled = false;
            cancel_next();
            return E_FAIL;
        }
        result = rife && nvidia_options.rife_async ? S_OK : queue->Wait(next.producer_fence.Get(), current.fence_value);
        if (FAILED(result)) {
            cancel_next();
            return result;
        }

        std::uint64_t fence_value=0;
        if(rife && nvidia_options.rife_async){
            result=queue_rife_work(slot,&next,false,&fence_value);
            slot.timing_pending=false;
            if(FAILED(result)){cancel_next();return result;}
        }else{
        ID3D12CommandList* lists[]{slot.command_list.Get()};
        queue->ExecuteCommandLists(1, lists);
        two_frame_capture_submission(queue.Get(), 1, lists);
        completion_unknown = true;
        fence_value = next_fence_value++;
        result = queue->Signal(fence.Get(), fence_value);
        if (FAILED(result)) {
            // GPU access was submitted: retain the lease rather than cancel
            // it when no completion fence can prove that access retired.
            synthesis_enabled = false;
            untracked_source = std::move(next);
            return result;
        }
        completion_unknown = false;
        slot.fence_value = fence_value;
        last_submitted_fence_value = fence_value;
        last_synthetic_fence_value = fence_value;
        }
        if (!current_destinations.empty()) {
            current_destinations[current_destination_index].fence_value = fence_value;
        }
        next_work_slot = (work_slot_index + 1U) %
            static_cast<std::uint32_t>(work_slots.size());
        result = history->retire_consumer(next.lease, fence.Get(), fence_value);
        if (FAILED(result)) {
            // Submission exists; retain ownership on retirement failure too.
            synthesis_enabled = false;
            untracked_source = std::move(next);
            return result;
        }
        output_ticket->inputs=submission_inputs(next);
        next.clear();
        fsr_stale_guide_gap = false;

        output_ticket->previous_serial = 0;
        output_ticket->current_serial = current.serial;
        output_ticket->fence_value = fence_value;
        output_ticket->synthetic_fence_value = fence_value;
        output_ticket->work_slot = work_slot_index;
        output_ticket->synthetic_destination_index =
            std::numeric_limits<std::uint32_t>::max();
        output_ticket->current_destination_index = current_destination_index;
        return S_OK;
    }

    [[nodiscard]] HRESULT submit_prime(
        const D3D12HistoryCaptureTicket& current,
        std::span<const D3D12ReprojectionView> current_source_views,
        std::uint32_t current_destination_index,
        D3D12FrameSynthesisTicket* output_ticket,
        std::shared_ptr<const DlssMotionVectorSet> motion_vectors,
        D3D12PresentationTransform presentation_transform) noexcept {
        rife_pair={};
        if (output_ticket == nullptr) {
            return E_POINTER;
        }
        *output_ticket = {};
        if (!synthesis_enabled || previous.active() || untracked_source.active() ||
            current.serial == 0 || current.fence_value == 0 ||
            !valid_view_layout(
                current_source_views,
                static_cast<UINT>(image_description.Width),
                image_description.Height,
                image_description.DepthOrArraySize) ||
            (!current_destinations.empty() &&
             current_destination_index >= current_destinations.size())) {
            return E_INVALIDARG;
        }
        // Before anything is asked about outstanding work. A copy still
        // pending holds its work slot and history lease, and the value it
        // will signal is the one submission_available and
        // wait_for_previous_submission both test, so a caller that never
        // flushed would otherwise read as permanently busy rather than
        // costing a frame of latency.
        const bool independent_rife_prime = rife && nvidia_options.rife_async;
        if (independent_rife_prime && pending_copy_slot != kNoPendingCopy) {
            return HRESULT_FROM_WIN32(ERROR_BUSY);
        }
        HRESULT result = S_OK;
        if (!independent_rife_prime) {
            static_cast<void>(flush_pending_copy());
            result = submission_available();
            if (FAILED(result)) {
                return result;
            }
        }
        if (!current_destinations.empty()) {
            result =
                destination_available(current_destinations[current_destination_index]);
            if (FAILED(result)) {
                return result;
            }
        }
        std::uint32_t work_slot_index = 0;
        result = acquire_work_slot(&work_slot_index);
        if (FAILED(result)) {
            return result;
        }

        RollingSource next{};
        result = acquire_source(current, current_source_views, &next);
        if (FAILED(result)) {
            return result;
        }
        next.motion_vectors = guides_in_slice_order(std::move(motion_vectors), current_source_views);
        next.presentation_transform = std::move(presentation_transform);
        const auto cancel_next = [this, &next]() noexcept {
            history->cancel_consumer(next.lease);
            next.clear();
        };
        result=place_aer_source_guides(next);
        if(FAILED(result)){cancel_next();return result;}
        if (generation_mode != D3D12FrameGenerationMode::ofxr &&
            !has_complete_game_motion_set(next)) {
            // FSR cannot recover from a prime that has no temporal guides: the
            // first later guide set would always be compared with this empty
            // anchor, rejected, retired, and followed by another empty prime.
            // Wait for the first complete DLSS set so the retained source can
            // participate in the next real temporal pair.
            if (generation_mode == D3D12FrameGenerationMode::fsr3)
                report_fsr_frame_generation_status(FsrFrameGenerationStatus::waiting_for_guides);
            else report_dlss_motion_vector_status(DlssMotionVectorStatus::waiting_for_dlss);
            bridge_flight_logger().event(
                BridgeFlightOperation::fsr_recovery,
                DXGI_ERROR_WAS_STILL_DRAWING,
                7,
                current.serial,
                current.fence_value);
            cancel_next();
            return DXGI_ERROR_WAS_STILL_DRAWING;
        }
        ID3D12Resource* const prime_destination =
            current_destinations.empty() ? nullptr
                : current_destinations[current_destination_index].resource.Get();
        if (prime_destination != nullptr && next.resource.Get() == prime_destination) {
            cancel_next();
            return E_INVALIDARG;
        }

        WorkSlot& slot = work_slots[work_slot_index];
        result = reset_work_slot(slot);
        if (FAILED(result)) {
            cancel_next();
            return result;
        }
        result = record_prime(
            slot,
            next,
            prime_destination);
        if (FAILED(result)) {
            synthesis_enabled = false;
            cancel_next();
            return result;
        }
        result = rife && nvidia_options.rife_async ? S_OK : queue->Wait(next.producer_fence.Get(), current.fence_value);
        if (FAILED(result)) {
            cancel_next();
            return result;
        }

        std::uint64_t fence_value = 0;
        result = execute_and_signal(
            slot, work_slot_index, &next, &fence_value, false);
        if (FAILED(result)) {
            if (next.active()) {
                cancel_next();
            }
            return result;
        }
        next.last_use_fence_value = fence_value;
        // Prime records no complete OFA stage interval. Do not expose its
        // unresolved timestamp slots as a generated pair to the profiler.
        slot.timing_pending = false;
        output_ticket->inputs=submission_inputs(next);
        previous = std::move(next);
        fsr_stale_guide_gap = false;
        if (!current_destinations.empty()) {
            current_destinations[current_destination_index].fence_value = fence_value;
        }
        next_work_slot = (work_slot_index + 1U) %
            static_cast<std::uint32_t>(work_slots.size());

        output_ticket->previous_serial = 0;
        output_ticket->current_serial = current.serial;
        output_ticket->fence_value = fence_value;
        output_ticket->synthetic_fence_value = last_synthetic_fence_value;
        output_ticket->work_slot = work_slot_index;
        output_ticket->synthetic_destination_index =
            std::numeric_limits<std::uint32_t>::max();
        output_ticket->current_destination_index = current_destination_index;
        return S_OK;
    }

    [[nodiscard]] HRESULT submit_pair(
        const D3D12HistoryCaptureTicket& current,
        std::span<const D3D12ReprojectionView> current_source_views,
        std::span<const D3D12ReprojectionView> synthetic_target_views,
        std::uint32_t synthetic_destination_index,
        std::uint32_t current_destination_index,
        D3D12FrameSynthesisTicket* output_ticket,
        const std::optional<OverlayPlacement>& debug_marker,
        std::shared_ptr<const DlssMotionVectorSet> motion_vectors,
        bool defer_current_copy,
        float interpolation_fraction,
        D3D12PresentationTransform presentation_transform,
        const std::optional<D3D12ExtraSynthetic>& extra_synthetic,
        bool allow_synthetic_camera, unsigned ofr_fresh_mask, bool current_output_unused, bool split_aer_first,
        bool separate_synthetic_ready, bool allow_queued_fidelity_pair, bool defer_extra_reuse) noexcept {
        ofr_paired = ofr_fresh_mask == 3;
        if(nvidia_options.ofr) {defer_current_copy=false;if(!extra_synthetic)interpolation_fraction=.5F;}
        rife_pair={}; // no abandoned pre-submission transaction survives a retry
        synthetic_fraction = usable_synthesis_fraction(interpolation_fraction, false);
        synthetic_camera_turned = {};
        synthetic_camera_requested=allow_synthetic_camera;
        fsr_pair_in_target_camera=true;
        if (output_ticket == nullptr) {
            return E_POINTER;
        }
        *output_ticket = {};
        std::span<const D3D12ReprojectionView> extra_target_views = current_source_views;
        extra_output.reset();
        if (extra_synthetic) {
            // Which check refused the extra outputs (synthesis_pair, result
            // 9000 + check): destinations, count and fractions.
            const auto refuse = [&](std::int64_t check) noexcept {
                bridge_flight_logger().event(BridgeFlightOperation::synthesis_pair, 9000 + check,
                    extra_synthetic->destination_index |
                        (std::uint64_t(extra_synthetic->third_destination_index) << 32),
                    synthetic_destination_index | (std::uint64_t(synthetic_destinations.size()) << 32),
                    (std::uint64_t(std::bit_cast<std::uint32_t>(extra_synthetic->interpolation_fraction)) << 32) |
                        std::bit_cast<std::uint32_t>(extra_synthetic->third_fraction));
                return E_INVALIDARG;
            };
            if (generation_mode == D3D12FrameGenerationMode::fsr3) return refuse(1);
            if (extra_synthetic->destination_index >= synthetic_destinations.size()) return refuse(2);
            if (extra_synthetic->destination_index == synthetic_destination_index) return refuse(3);
            if (!std::isfinite(extra_synthetic->interpolation_fraction) ||
                extra_synthetic->interpolation_fraction <= 0.05F ||
                extra_synthetic->interpolation_fraction >= 0.95F) return refuse(4);
            const bool has_third = extra_synthetic->third_destination_index != UINT32_MAX;
            const bool has_fourth = extra_synthetic->fourth_destination_index != UINT32_MAX;
            const bool has_fifth = extra_synthetic->fifth_destination_index != UINT32_MAX;
            if ((has_fourth && !has_third) || (has_fifth && !has_fourth)) return refuse(5);
            // 5X/6X (4 or 5 synthetic outputs) are supported for OpticalFlow, Hybrid, and RIFE
            // (excluded for AER, FSR, and native DLSS-G).
            if ((has_fourth || has_fifth) && (native_dlss || nvidia_options.ofr)) return refuse(11);
            const std::array<std::uint32_t, 3> upper_dests{
                extra_synthetic->third_destination_index,
                extra_synthetic->fourth_destination_index,
                extra_synthetic->fifth_destination_index,
            };
            const std::array<float, 3> upper_fracs{
                extra_synthetic->third_fraction,
                extra_synthetic->fourth_fraction,
                extra_synthetic->fifth_fraction,
            };
            const std::array<std::span<const D3D12ReprojectionView>, 3> upper_views{
                extra_synthetic->third_views,
                extra_synthetic->fourth_views,
                extra_synthetic->fifth_views,
            };
            float prev_frac = extra_synthetic->interpolation_fraction;
            for (std::size_t u = 0; u < upper_dests.size(); ++u) {
                const auto dest = upper_dests[u];
                if (dest == UINT32_MAX) break;
                if (dest >= synthetic_destinations.size()) return refuse(6);
                if (dest == synthetic_destination_index || dest == extra_synthetic->destination_index) return refuse(7);
                for (std::size_t prev = 0; prev < u; ++prev) {
                    if (dest == upper_dests[prev]) return refuse(7);
                }
                if (!std::isfinite(upper_fracs[u]) || upper_fracs[u] <= prev_frac ||
                    upper_fracs[u] >= .95F) return refuse(8);
                if (!upper_views[u].empty() && (!valid_view_layout(upper_views[u],
                    static_cast<UINT>(image_description.Width), image_description.Height, image_description.DepthOrArraySize) ||
                    upper_views[u].size() != current_source_views.size() ||
                    !same_view_layout(current_source_views, upper_views[u], image_description.DepthOrArraySize))) return refuse(9);
                prev_frac = upper_fracs[u];
            }
            if(rife && extra_synthetic->interpolation_fraction<=synthetic_fraction)return refuse(10);
            extra_output = extra_synthetic;
            if (!extra_synthetic->target_views.empty()) extra_target_views = extra_synthetic->target_views;
        }
        // Only a caller which discards this current endpoint may opt in.
        // Keep transitions, command lists, leases and the original completion
        // fence: they protect source reuse and async RIFE fallback as well.
        const bool omit_current_write=current_output_unused && nvidia_options.ofr &&
            (ofr_fresh_mask==1 || ofr_fresh_mask==2) && !extra_output &&
            generation_mode==D3D12FrameGenerationMode::ofxr && !nvidia_options.hybrid &&
            !motion_vectors && !debug_marker && !two_frame_capture_images_active();
        const bool repeated_capture =
            previous.active() && current.serial == previous.ticket.serial &&
            current.fence_value == previous.ticket.fence_value &&
            current.slot == previous.ticket.slot &&
            current.source_index == previous.ticket.source_index;
        const bool advanced_capture =
            previous.active() &&
            previous.ticket.serial != std::numeric_limits<std::uint64_t>::max() &&
            current.serial == previous.ticket.serial + 1U &&
            current.slot != previous.ticket.slot;
        const bool stale_guide_gapped_capture =
            generation_mode == D3D12FrameGenerationMode::fsr3 &&
            fsr_stale_guide_gap && previous.active() &&
            previous.ticket.serial != std::numeric_limits<std::uint64_t>::max() &&
            current.serial > previous.ticket.serial &&
            current.slot != previous.ticket.slot;
        if (!synthesis_enabled || !previous.active() || untracked_source.active() ||
            current.serial == 0 || current.fence_value == 0 ||
            previous.ticket.serial == std::numeric_limits<std::uint64_t>::max() ||
            (!repeated_capture && !advanced_capture &&
             !stale_guide_gapped_capture) ||
            previous.view_count !=
                static_cast<UINT>(current_source_views.size()) ||
            synthetic_target_views.size() != current_source_views.size() ||
            extra_target_views.size() != current_source_views.size() ||
            !valid_view_layout(
                current_source_views,
                static_cast<UINT>(image_description.Width),
                image_description.Height,
                image_description.DepthOrArraySize) ||
            !valid_view_layout(
                synthetic_target_views,
                static_cast<UINT>(image_description.Width),
                image_description.Height,
                image_description.DepthOrArraySize) ||
            !valid_view_layout(
                extra_target_views,
                static_cast<UINT>(image_description.Width),
                image_description.Height,
                image_description.DepthOrArraySize) ||
            synthetic_destination_index >= synthetic_destinations.size() ||
            (!current_destinations.empty() &&
             current_destination_index >= current_destinations.size())) {
            return E_INVALIDARG;
        }
        const std::span<const D3D12ReprojectionView> previous_views(
            previous.views.data(),
            previous.view_count);
        if (!same_view_layout(
                previous_views,
                current_source_views,
                image_description.DepthOrArraySize) ||
            !same_view_layout(
                current_source_views,
                synthetic_target_views,
                image_description.DepthOrArraySize) ||
            !same_view_layout(
                current_source_views,
                extra_target_views,
                image_description.DepthOrArraySize)) {
            return E_INVALIDARG;
        }
        const std::array<std::span<const D3D12ReprojectionView>, kMaxSyntheticOutputs> output_target_views{
            synthetic_target_views,
            extra_target_views,
            extra_output && !extra_output->third_views.empty() ? extra_output->third_views : current_source_views,
            extra_output && !extra_output->fourth_views.empty() ? extra_output->fourth_views : current_source_views,
            extra_output && !extra_output->fifth_views.empty() ? extra_output->fifth_views : current_source_views,
        };
        for (std::size_t view_index = 0;
             view_index < current_source_views.size();
             ++view_index) {
            const D3D12ReprojectionView& current_view =
                current_source_views[view_index];
            if (!valid_view(current_view) ||
                !rect_within_resource(
                    current_view.image_rect,
                    static_cast<UINT>(image_description.Width),
                    image_description.Height)) {
                return E_INVALIDARG;
            }
            for (std::size_t output = 0; output < output_target_views.size(); ++output) {
                const D3D12ReprojectionView& target_view =
                    output_target_views[output][view_index];
                if (!valid_view(target_view) ||
                    !rect_within_resource(
                        target_view.image_rect,
                        static_cast<UINT>(image_description.Width),
                        image_description.Height) ||
                    !(allow_synthetic_camera ? same_projection(current_view, target_view) : same_camera(current_view, target_view))) {
                    return E_INVALIDARG;
                }
                const auto rotation = target_to_current_rotation(current_view, target_view);
                synthetic_camera_rotations[output][view_index] = rotation;
                synthetic_camera_turned[output] =
                    synthetic_camera_turned[output] || camera_turned(rotation);
            }
        }
        if (allow_luke_guide_device_alias && bridge_flight_logger().ram_enabled()) {
            const auto identity = reinterpret_cast<std::uint64_t>(previous.producer_fence.Get());
            bridge_flight_logger().event(BridgeFlightOperation::luke_temporal_pair,
                0, identity, previous.ticket.serial, current.serial);
            bridge_flight_logger().event(BridgeFlightOperation::luke_temporal_pair,
                1, identity, current.serial,
                (static_cast<std::uint64_t>(current_destination_index) << 32) | synthetic_destination_index);
            const std::span<const D3D12ReprojectionView> cameras[]{
                previous_views, current_source_views, synthetic_target_views};
            for (int phase = 0; phase < 3; ++phase)
                for (std::size_t view = 0; view < cameras[phase].size(); ++view) {
                    const auto& camera = cameras[phase][view];
                    const float values[]{camera.pose.position.x, camera.pose.position.y, camera.pose.position.z,
                        camera.pose.orientation.x, camera.pose.orientation.y, camera.pose.orientation.z,
                        camera.pose.orientation.w, camera.fov.angle_left, camera.fov.angle_right,
                        camera.fov.angle_up, camera.fov.angle_down, 0.0f};
                    for (int pair = 0; pair < 6; ++pair) {
                        std::uint32_t x{}, y{};
                        std::memcpy(&x, &values[pair * 2], sizeof(x));
                        std::memcpy(&y, &values[pair * 2 + 1], sizeof(y));
                        bridge_flight_logger().event(BridgeFlightOperation::luke_temporal_pose,
                            phase * 100 + view * 10 + pair, identity,
                            phase == 0 ? previous.ticket.serial : current.serial,
                            (static_cast<std::uint64_t>(x) << 32) | y);
                    }
                }
        }
        // NVIDIA D3D11 interop and RIFE submit per-slot command resources
        // without touching shared optical-flow buffers. A prior pair may still
        // be executing if the next slot and destinations are free. Deferred-copy
        // and shared-resource routes flush first and retain the complete-
        // submission fence gate.
        const bool independent_rife_pair =
            rife && (!defer_current_copy || nvidia_options.rife_async);
        const bool independent_nvidia_pair =
            backend == D3D12OpticalFlowBackend::nvidia && (!defer_current_copy || separate_synthetic_ready);
        if ((independent_rife_pair || independent_nvidia_pair) && pending_copy_slot != kNoPendingCopy) {
            return HRESULT_FROM_WIN32(ERROR_BUSY);
        }
        const bool independent_fidelity_pair=allow_queued_fidelity_pair &&
            backend==D3D12OpticalFlowBackend::fidelity_fx && (!defer_current_copy || separate_synthetic_ready) &&
            generation_mode==D3D12FrameGenerationMode::ofxr && !nvidia_options.ofr && !rife && !native_dlss;
        // 0.2 submits ordered FidelityFX pairs into an available work slot.
        // The whole-previous-submission CPU gate needlessly serializes those
        // independent slots. Per-slot, destination and history fences below
        // still protect every overwrite; all shared GPU work remains ordered
        // on the same synthesis queue.
        if (independent_fidelity_pair && pending_copy_slot!=kNoPendingCopy)
            return HRESULT_FROM_WIN32(ERROR_BUSY);
        if (!independent_rife_pair && !independent_nvidia_pair && !independent_fidelity_pair) {
            static_cast<void>(flush_pending_copy());
            const HRESULT previous_result = submission_available();
            if (FAILED(previous_result)) {
                return previous_result;
            }
        }
        HRESULT result = S_OK;
        if (!current_destinations.empty()) {
            result = destination_available(current_destinations[current_destination_index]);
            if (FAILED(result)) {
                return result;
            }
        }
        result = destination_available(
            synthetic_destinations[synthetic_destination_index]);
        if (FAILED(result)) {
            return result;
        }
        // Only S1 is written by the first list. S2 remains on this queue's
        // deferred tail, whose owner acquires S2 before submitting its writes.
        const bool per_output_reuse=defer_extra_reuse && independent_fidelity_pair &&
            nvidia_options.hybrid && separate_synthetic_ready && defer_current_copy &&
            extra_output && extra_output->third_destination_index==UINT32_MAX;
        if(defer_extra_reuse && !per_output_reuse)return E_INVALIDARG;
        for(UINT out=1;out<synthetic_output_count();++out) {
            if(per_output_reuse)continue;
            result = destination_available(synthetic_destinations[synthetic_output_destination(out,synthetic_destination_index)]);
            if (FAILED(result)) return result;
        }
        std::uint32_t work_slot_index = 0;
        result = acquire_work_slot(&work_slot_index);
        if (FAILED(result)) {
            return result;
        }

        if (repeated_capture) {
            ID3D12Resource* const repeated_resource = previous.resource.Get();
            ID3D12Resource* const synthetic_destination =
                synthetic_destinations[synthetic_destination_index].resource.Get();
            ID3D12Resource* const current_destination =
                current_destinations.empty() ? nullptr
                    : current_destinations[current_destination_index].resource.Get();
            if (repeated_resource == synthetic_destination ||
                (current_destination != nullptr && repeated_resource == current_destination)) {
                return E_INVALIDARG;
            }
            for (UINT out = 1U; out < synthetic_output_count(); ++out) {
                if (repeated_resource == synthetic_destinations[synthetic_output_destination(out, synthetic_destination_index)].resource.Get()) {
                    return E_INVALIDARG;
                }
            }

            WorkSlot& slot = work_slots[work_slot_index];
            result = reset_work_slot(slot);
            if (FAILED(result)) {
                return result;
            }
            slot.omit_current_write=omit_current_write;
            result = record_repeated_pair(
                slot,
                previous,
                current_source_views,
                synthetic_target_views,
                synthetic_destination_index,
                current_destination_index,
                debug_marker);
            if (FAILED(result)) {
                synthesis_enabled = false;
                return result;
            }
            if (slot.synthesis_command_list != nullptr) {
                result = slot.synthesis_command_list->Close();
                if (FAILED(result)) {
                    synthesis_enabled = false;
                    return result;
                }
            }

            RollingSource no_new_source{};
            std::uint64_t fence_value = 0;
            result = execute_and_signal(
                slot, work_slot_index, &no_new_source, &fence_value, false);
            if (FAILED(result)) {
                return result;
            }

            previous.ticket = current;
            previous.view_count = static_cast<UINT>(current_source_views.size());
            std::copy(
                current_source_views.begin(),
                current_source_views.end(),
                previous.views.begin());
            previous.last_use_fence_value = fence_value;
            if (!current_destinations.empty()) {
                current_destinations[current_destination_index].fence_value = fence_value;
            }
            synthetic_destinations[synthetic_destination_index].fence_value = fence_value;
            for(UINT out=1;out<synthetic_output_count();++out)synthetic_destinations[synthetic_output_destination(out,synthetic_destination_index)].fence_value=fence_value;
            next_work_slot = (work_slot_index + 1U) %
                static_cast<std::uint32_t>(work_slots.size());

            if (native_dlss) {
                auto receipt=std::make_shared<D3D12NativeFrameResult>();
                receipt->outputs=synthetic_output_count();receipt->skip=1;receipt->detail=20;
                receipt->mask.store(0,std::memory_order_release);
                output_ticket->native_result=std::move(receipt);
                bridge_flight_logger().event(BridgeFlightOperation::native_dlssg_record,1,0,20,0);
            }
            if(rife)output_ticket->native_result=slot.rife_result;
            output_ticket->previous_serial = current.serial;
            output_ticket->current_serial = current.serial;
            output_ticket->fence_value = fence_value;
            output_ticket->work_slot = work_slot_index;
            output_ticket->synthetic_destination_index =
                synthetic_destination_index;
            output_ticket->current_destination_index = current_destination_index;
            output_ticket->held_capture=true;
            if(slot.omit_current_write)bridge_flight_logger().event(
                BridgeFlightOperation::presenter_transition,112000,current.serial,1,ofr_fresh_mask);
        output_ticket->aer_retimed=nvidia_options.ofr;
        output_ticket->synthetics_in_target_camera = true;
            return S_OK;
        }

        RollingSource next{};
        result = acquire_source(current, current_source_views, &next);
        if (FAILED(result)) {
            return result;
        }
        next.motion_vectors = guides_in_slice_order(std::move(motion_vectors), current_source_views);
        next.presentation_transform = std::move(presentation_transform);
        const auto cancel_next = [this, &next]() noexcept {
            history->cancel_consumer(next.lease);
            next.clear();
        };
        ID3D12Resource* const synthetic_destination =
            synthetic_destinations[synthetic_destination_index].resource.Get();
        ID3D12Resource* const current_destination =
            current_destinations.empty() ? nullptr
                : current_destinations[current_destination_index].resource.Get();
        bool extra_aliases_source = false;
        for (UINT out = 1U; out < synthetic_output_count(); ++out) {
            ID3D12Resource* const out_res =
                synthetic_destinations[synthetic_output_destination(out, synthetic_destination_index)].resource.Get();
            if (previous.resource.Get() == out_res || next.resource.Get() == out_res) {
                extra_aliases_source = true;
                break;
            }
        }
        if (previous.resource.Get() == next.resource.Get() ||
            previous.resource.Get() == synthetic_destination ||
            (current_destination != nullptr && previous.resource.Get() == current_destination) ||
            next.resource.Get() == synthetic_destination ||
            (current_destination != nullptr && next.resource.Get() == current_destination) ||
            extra_aliases_source) {
            cancel_next();
            return E_INVALIDARG;
        }

        // Reject an incomplete AER receipt before recording any provider work.
        // A later complete frame may prime again; missing guides do not burn
        // the persistent provider or leave its command list recording open.
        result=wait_aer_guide_dependencies(previous,next,nullptr,true);
        if(FAILED(result)) {
            if(rife) { next.motion_vectors.reset(); result=S_OK; }
            else { cancel_next(); return result; }
        }
        WorkSlot& slot = work_slots[work_slot_index];
        result = reset_work_slot(slot);
        if (FAILED(result)) {
            cancel_next();
            return result;
        }
        slot.omit_current_write=omit_current_write;
        slot.separate_synthetic_ready=separate_synthetic_ready && !defer_current_copy &&
            generation_mode==D3D12FrameGenerationMode::ofxr && !nvidia_options.ofr &&
            !rife && !native_dlss && !extra_output;
        slot.optical_first_split=separate_synthetic_ready && defer_current_copy && extra_output &&
            (backend==D3D12OpticalFlowBackend::fidelity_fx || backend==D3D12OpticalFlowBackend::nvidia) &&
            nvidia_options.hybrid &&
            generation_mode==D3D12FrameGenerationMode::ofxr && !nvidia_options.ofr && !rife && !native_dlss;
        slot.aer_streamed=split_aer_first && nvidia_options.ofr && ofr_paired &&
            backend==D3D12OpticalFlowBackend::nvidia && generation_mode==D3D12FrameGenerationMode::ofxr &&
            !rife && !native_dlss && !nvidia_options.hybrid && !next.motion_vectors && !extra_output &&
            image_description.DepthOrArraySize==1 && current_source_views.size()==1;
        slot.aer_early_copy=slot.aer_streamed && current_source_views[0].logical_eye==(nvidia_options.ofr_swap?0U:1U);
        // R22 applies to OFXR vectors, Hybrid, RIFE Guided [DLSS] and native DLSS-G only.
        // FSR consumes its unchanged release-bound guides; no extra pass there.
        const bool allow_compose = (generation_mode != D3D12FrameGenerationMode::fsr3 || nvidia_options.ofr) &&
            (!rife || rife_anti_shimmer_mode()>=2 || hybrid_hud_fix_enabled());
        if (allow_compose && next.motion_vectors) {
            bool bridged = false;
            for (const auto& eye : next.motion_vectors->eyes)
                bridged |= eye && eye->bridge != nullptr;
            if (bridged) {
                if (!guide_composer_tried) {
                    guide_composer_tried = true;
                    guide_composer_ready = SUCCEEDED(guide_composer.initialize(device.Get()));
                }
                if (guide_composer_ready) {
                    slot.guide_composer_inputs = next.motion_vectors;
                    next.motion_vectors = guide_composer.compose(slot.command_list.Get(),
                        static_cast<UINT>(work_slot_index), next.motion_vectors,
                        {next.views.data(), next.view_count},nvidia_options.ofr && (nvidia_options.hybrid || rife));
                    if (rife && next.motion_vectors.get() != slot.guide_composer_inputs.get())
                        slot.rife_commands_before_generate = true;
                }
                // AER N1 is admitted only for composition. Allocation/shader
                // failure must not silently fall through with opposite-eye MV.
                if(nvidia_options.ofr)for(const auto& eye:next.motion_vectors->eyes)
                    if(eye && eye->bridge && eye->raw_motion_native_span_confirmed &&
                        eye->raw_motion_native_span==1) {
                        if(rife) {
                            next.motion_vectors.reset();
                            slot.rife_commands_before_generate=false;
                            break;
                        }
                        slot.command_list->Close();slot.current_copy_command_list->Close();
                        if(slot.synthesis_command_list)slot.synthesis_command_list->Close();
                        cancel_next();return kD3D12FrameSynthesisStaleGuides;
                    }
            }
        }
        // Composition must see the complete native grids. Crop only the
        // consumer's metadata afterwards, and retain that same mapping in A.
        result=place_aer_source_guides(next);
        if(FAILED(result)) {
            if(rife) {
                next.motion_vectors.reset();
                result=S_OK;
            } else {
                slot.command_list->Close();slot.current_copy_command_list->Close();
                if(slot.synthesis_command_list)slot.synthesis_command_list->Close();
                cancel_next();return result;
            }
        }
        bool used_game_motion = false;
        result = record_pair(
            slot,
            previous,
            next,
            synthetic_target_views,
            synthetic_destination_index,
            current_destination_index,
            debug_marker,
            &used_game_motion);
        if (FAILED(result)) {
            if (generation_mode == D3D12FrameGenerationMode::fsr3 &&
                result != DXGI_ERROR_WAS_STILL_DRAWING &&
                result != kD3D12FrameSynthesisStaleGuides) {
                bridge_flight_logger().event(
                    BridgeFlightOperation::fsr_submit_stage,
                    result, 1, work_slot_index, current.serial);
            }
            // A DLSS guide pair can be incomplete during startup, reset, or a
            // transient eye mismatch. The layer will discard this transaction,
            // clear continuity and prime again on the next application frame.
            // Keep the synthesizer alive so the first incomplete pair cannot
            // permanently burn the FSR route.
            const bool fsr_guides_not_ready =
                generation_mode == D3D12FrameGenerationMode::fsr3 &&
                (result == DXGI_ERROR_WAS_STILL_DRAWING ||
                 result == kD3D12FrameSynthesisStaleGuides);
            if (fsr_guides_not_ready) {
                // record_fsr_pair reports this only before recording GPU work.
                // Close the freshly reset lists so the same work slot can be
                // reset and reused when the layer primes the next frame.
                HRESULT close_result = slot.command_list->Close();
                if (SUCCEEDED(close_result)) {
                    close_result = slot.current_copy_command_list->Close();
                }
                if (SUCCEEDED(close_result) &&
                    slot.synthesis_command_list != nullptr) {
                    close_result = slot.synthesis_command_list->Close();
                }
                if (FAILED(close_result)) {
                    synthesis_enabled = false;
                    cancel_next();
                    return close_result;
                }
            } else {
                synthesis_enabled = false;
            }
            cancel_next();
            if (result == kD3D12FrameSynthesisStaleGuides) {
                // This capture was intentionally passed through. Permit the
                // retained source to pair with the next capture even though
                // their history serials will no longer be consecutive.
                fsr_stale_guide_gap = true;
            }
            return result;
        }
        const bool aer_retimed=nvidia_options.ofr && (!native_dlss || native_pair_generated);
        if(nvidia_options.ofr && nvidia_options.hybrid && !native_dlss && !rife &&
            next.view_count==1 && next.motion_vectors && next.motion_vectors->eyes[0] &&
            two_frame_capture_images_active()) {
            const auto& guide=*next.motion_vectors->eyes[0];
            const auto eye=next.motion_vectors->resolved_eye>=0
                ?unsigned(next.motion_vectors->resolved_eye):next.views[0].logical_eye;
            const auto key=guide.stream^(std::uint64_t(eye)<<63);
            if(two_frame_capture_claim_dlssg_pair(key)) {
                // The actual composition list, before AER endpoint selection.
                // Every readback is associated with its existing submission.
                auto* list=backend==D3D12OpticalFlowBackend::nvidia
                    ?slot.synthesis_command_list.Get():slot.command_list.Get();
                const auto shot=[&](const char* stage,ID3D12Resource* image,D3D12_RESOURCE_STATES state) {
                    if(!image)return;
                    TwoFrameImageInfo info{};info.stage=stage;info.stream=guide.stream;
                    info.capture_serial=guide.publication;info.eye=int(eye);
                    info.width=UINT(image->GetDesc().Width);info.height=image->GetDesc().Height;
                    info.scale_x=guide.scale_x;info.scale_y=guide.scale_y;
                    two_frame_capture_record_ng_x(info,device.Get(),list,image,state);
                };
                shot("hybrid_previous_eye",previous.resource.Get(),D3D12_RESOURCE_STATE_COMMON);
                // B stays shader-readable until the deferred current-copy list.
                shot("hybrid_current_eye",next.resource.Get(),kShaderReadState);
                shot("hybrid_generated_eye",synthetic_destination,release_state);
                shot("hybrid_same_eye_motion",guide.motion_vectors.Get(),guide.resource_state);
                shot("hybrid_guide_depth",guide.depth.Get(),guide.depth_resource_state);
                const auto& original=slot.guide_composer_inputs;
                if(original && original->eyes[0])
                    shot("hybrid_native_motion",original->eyes[0]->motion_vectors.Get(),original->eyes[0]->resource_state);
                const auto mr=guide_motion_rect(guide),dr=guide_depth_rect(guide);
                const auto bits=[](float f){std::uint32_t b;std::memcpy(&b,&f,4);return b;};
                const auto pair=[&](float a,float b){return (std::uint64_t(bits(a))<<32)|bits(b);};
                two_frame_capture_timeline("hybrid_motion_crop",eye,guide.publication,pair(mr[0],mr[1]),pair(mr[2],mr[3]));
                two_frame_capture_timeline("hybrid_depth_crop",eye,guide.publication,pair(dr[0],dr[1]),pair(dr[2],dr[3]));
                TwoFrameGuideContract c{};c.stage="hybrid_pair";c.stream=guide.stream;c.publication=guide.publication;
                c.serial=guide.serial;c.previous_serial=guide.previous_serial;c.source_eye=c.destination_eye=int(eye);
                c.motion_width=guide.motion_width;c.motion_height=guide.motion_height;
                c.depth_width=guide.depth_width;c.depth_height=guide.depth_height;
                c.output_width=guide.output_width;c.output_height=guide.output_height;
                c.scale_x=guide.scale_x;c.scale_y=guide.scale_y;c.jitter_x=guide.jitter_x;c.jitter_y=guide.jitter_y;
                c.view_to_clip=c.camera_view_to_clip=guide.camera_view_to_clip;
                c.clip_to_view=c.camera_clip_to_view=guide.camera_clip_to_view;
                c.raw_motion_native_span=guide.raw_motion_native_span;c.color_origin_token=guide.color_origin_token;
                c.native_production_sequence=guide.native_production_sequence;
                c.native_same_publication=guide.previous_same_guide?guide.previous_same_guide->publication:0;
                const auto& a=previous.views[0].pose;const auto& b=next.views[0].pose;
                c.source_pose={a.position.x,a.position.y,a.position.z};c.destination_pose={b.position.x,b.position.y,b.position.z};
                c.source_orientation={a.orientation.x,a.orientation.y,a.orientation.z,a.orientation.w};
                c.destination_orientation={b.orientation.x,b.orientation.y,b.orientation.z,b.orientation.w};
                two_frame_capture_guide_contract(c);
            }
        }
        if(aer_retimed && ofr_paired && !slot.aer_early_copy && !extra_output) {
            auto* list=slot.current_copy_command_list.Get();
            auto barrier=transition_barrier(current_destination,release_state,D3D12_RESOURCE_STATE_COPY_DEST);
            list->ResourceBarrier(1,&barrier);
            record_ofr_endpoints(list,previous.resource.Get(),synthetic_destination,current_destination,
                {next.views.data(),next.view_count});
            barrier=transition_barrier(current_destination,D3D12_RESOURCE_STATE_COPY_DEST,release_state);
            list->ResourceBarrier(1,&barrier);
        }
        if(slot.aer_early_copy) {
            result=slot.current_copy_command_list->Close();
            if(SUCCEEDED(result))result=queue->Wait(previous.producer_fence.Get(),previous.ticket.fence_value);
            if(FAILED(result)){synthesis_enabled=false;cancel_next();return result;}
            ID3D12CommandList* early[]{slot.current_copy_command_list.Get()};queue->ExecuteCommandLists(1,early);
            completion_unknown=true;
            const auto value=next_fence_value++;
            result=queue->Signal(fence.Get(),value);
            if(FAILED(result)){synthesis_enabled=false;untracked_source=std::move(next);return result;}
            slot.aer_first_fence=value;slot.fence_value=value;
            last_submitted_fence_value=value;
        }
        result = wait_aer_guide_dependencies(previous,next,slot.guide_composer_inputs.get(),false,
            (rife && nvidia_options.rife_async) ? &slot.rife_guide_waits : nullptr);
        if(FAILED(result)) {
            synthesis_enabled=false;
            cancel_next();
            return result;
        }
        result = rife && nvidia_options.rife_async ? S_OK : queue->Wait(
            previous.producer_fence.Get(),
            previous.ticket.fence_value);
        if (FAILED(result)) {
            if (generation_mode == D3D12FrameGenerationMode::fsr3) {
                bridge_flight_logger().event(
                    BridgeFlightOperation::fsr_submit_stage,
                    result, 2, previous.ticket.fence_value, current.serial);
            }
            cancel_next();
            return result;
        }
        result = rife && nvidia_options.rife_async ? S_OK : queue->Wait(next.producer_fence.Get(), current.fence_value);
        if (FAILED(result)) {
            if (generation_mode == D3D12FrameGenerationMode::fsr3) {
                bridge_flight_logger().event(
                    BridgeFlightOperation::fsr_submit_stage,
                    result, 3, current.fence_value, current.serial);
            }
            cancel_next();
            return result;
        }

        std::uint64_t fence_value = 0;
        if(per_output_reuse)slot.cancel_history={previous.resource,next.resource};
        result = backend == D3D12OpticalFlowBackend::nvidia && !used_game_motion
                     ? execute_nvidia_and_signal(
                           slot, work_slot_index, &next, &fence_value,
                           defer_current_copy)
                     : execute_and_signal(
                           slot, work_slot_index, &next, &fence_value,
                           defer_current_copy);
        if (FAILED(result)) {
            if (generation_mode == D3D12FrameGenerationMode::fsr3) {
                bridge_flight_logger().event(
                    BridgeFlightOperation::fsr_submit_stage,
                    result, 4, work_slot_index, current.serial);
            }
            if (next.active()) {
                cancel_next();
            }
            return result;
        }
        if (generation_mode == D3D12FrameGenerationMode::fsr3) {
            last_fsr_context_fence_values[active_fsr_domain] = fence_value;
        }
        if(nvidia_options.ofr && !slot.aer_early_copy) last_synthetic_fence_value=fence_value;
        if (native_dlss) native_dlss->submitted(fence.Get(), fence_value, last_synthetic_fence_value);
        if (!rife && (used_game_motion || hybrid_guides_used) && (!native_dlss || native_pair_generated)) report_dlss_motion_vector_use();

        next.last_use_fence_value = fence_value;
        result = history->retire_consumer(
            previous.lease,
            fence.Get(),
            fence_value);
        if (FAILED(result)) {
            if (generation_mode == D3D12FrameGenerationMode::fsr3) {
                bridge_flight_logger().event(
                    BridgeFlightOperation::fsr_submit_stage,
                    result, 5, fence_value, current.serial);
            }
            synthesis_enabled = false;
            untracked_source = std::move(next);
            return result;
        }

        output_ticket->inputs=submission_inputs(previous,&next);
        const std::uint64_t previous_serial = previous.ticket.serial;
        previous = std::move(next);
        fsr_stale_guide_gap = false;
        if (!current_destinations.empty()) {
            current_destinations[current_destination_index].fence_value = fence_value;
        }
        synthetic_destinations[synthetic_destination_index].fence_value =
            per_output_reuse?last_synthetic_fence_value:fence_value;
            for(UINT out=1;out<synthetic_output_count();++out)synthetic_destinations[synthetic_output_destination(out,synthetic_destination_index)].fence_value=fence_value;
        next_work_slot = (work_slot_index + 1U) %
            static_cast<std::uint32_t>(work_slots.size());

        if (native_dlss) output_ticket->native_result = native_dlss->last_result();
        if(rife)output_ticket->native_result=slot.rife_result;
        output_ticket->aer_streamed=slot.aer_streamed;
        output_ticket->aer_retimed=aer_retimed;
        output_ticket->used_game_motion=!rife && (used_game_motion || hybrid_guides_used) &&
            (!native_dlss || native_pair_generated);
        output_ticket->previous_serial = previous_serial;
        output_ticket->current_serial = current.serial;
        output_ticket->fence_value = fence_value;
        output_ticket->synthetic_fence_value = last_synthetic_fence_value;
        output_ticket->work_slot = work_slot_index;
        output_ticket->synthetic_destination_index = synthetic_destination_index;
        output_ticket->current_destination_index = current_destination_index;
        // A skipped native pair copied B into its outputs.
        output_ticket->synthetics_in_target_camera = generation_mode==D3D12FrameGenerationMode::fsr3 ? fsr_pair_in_target_camera : (!native_dlss || native_pair_generated);
        if(slot.omit_current_write)bridge_flight_logger().event(
            BridgeFlightOperation::presenter_transition,112000,current.serial,0,ofr_fresh_mask);
        return S_OK;
    }

    [[nodiscard]] HRESULT retire_previous() noexcept {
        if (completion_unknown || untracked_source.active()) {
            synthesis_enabled = false;
            return HRESULT_FROM_WIN32(ERROR_IO_INCOMPLETE);
        }
        if (!previous.active()) { fsr_stale_guide_gap = false; return S_OK; }
        if (previous.last_use_fence_value == 0) {
            // A tracked real source was never read by synthesis. It has no
            // consumer GPU fence to retire against.
            history->cancel_consumer(previous.lease);
            previous.clear();
            fsr_stale_guide_gap = false;
            return S_OK;
        }
        if (fence == nullptr) {
            synthesis_enabled = false;
            return E_UNEXPECTED;
        }
        const HRESULT result = history->retire_consumer(
            previous.lease,
            fence.Get(),
            previous.last_use_fence_value);
        if (FAILED(result)) {
            synthesis_enabled = false;
            return result;
        }
        previous.clear();
        fsr_stale_guide_gap = false;
        return S_OK;
    }


    [[nodiscard]] HRESULT wait_for_idle() noexcept {
        // last_submitted_fence_value is the value a deferred copy will signal,
        // so waiting for it without submitting that copy would never return.
        static_cast<void>(flush_pending_copy());
        HRESULT result = retire_previous();
        if (FAILED(result)) {
            return result;
        }
        result = wait_for_fence(fence.Get(), last_submitted_fence_value);
        if (FAILED(result)) {
            synthesis_enabled = false;
            return result;
        }
        if (backend == D3D12OpticalFlowBackend::nvidia || native_dlss) {
            result = wait_for_fence(
                nvidia_fence.Get(),
                last_nvidia_fence_value);
            if (FAILED(result)) {
                synthesis_enabled = false;
                return result;
            }
            for (UINT eye_index = 1; eye_index < kMaxReprojectionViews; ++eye_index) {
                if (nvidia_eye_fences[eye_index] != nullptr &&
                    last_nvidia_eye_fence_values[eye_index] != 0) {
                    result = wait_for_fence(
                        nvidia_eye_fences[eye_index].Get(),
                        last_nvidia_eye_fence_values[eye_index]);
                    if (FAILED(result)) {
                        synthesis_enabled = false;
                        return result;
                    }
                }
            }
        }
        result = history->wait_for_idle();
        if (FAILED(result)) {
            synthesis_enabled = false;
        }
        retired_splat_resources.clear();
        return result;
    }
};

D3D12FrameSynthesizer::D3D12FrameSynthesizer() noexcept = default;

D3D12FrameSynthesizer::~D3D12FrameSynthesizer() {
    try {
        std::scoped_lock lock(mutex_);
        if (impl_ != nullptr && FAILED(impl_->wait_for_idle())) {
            // Keep every resource and active history lease alive when an
            // executed submission cannot be proven complete.
            static_cast<void>(impl_.release());
        }
    } catch (...) {
        // Destruction must not let synchronization failures escape.
    }
}

HRESULT D3D12FrameSynthesizer::initialize(
    ID3D12Device* device,
    ID3D12CommandQueue* queue,
    std::shared_ptr<D3D12SwapchainHistory> history,
    std::span<ID3D12Resource* const> current_destination_images,
    std::span<ID3D12Resource* const> synthetic_destination_images,
    DXGI_FORMAT view_format,
    D3D12_RESOURCE_STATES release_state,
    D3D12OpticalFlowBackend backend,
    D3D12NvidiaOpticalFlowOptions nvidia_options,
    bool enable_nvidia_gpu_timing,
    D3D12FrameGenerationMode generation_mode,
    bool allow_luke_guide_device_alias,
    bool defer_flow_resources,
    bool isolated_submission_queue) noexcept {
    try {
        std::scoped_lock lock(mutex_);
        if (impl_ != nullptr) {
            return HRESULT_FROM_WIN32(ERROR_ALREADY_INITIALIZED);
        }
        auto candidate = std::make_unique<Impl>();
        // initialize records/allocates but never submits this engine's work.
        // Failure cleanup must not drain unrelated commands on its queue.
        candidate->copy_resources_retired=true;
        const HRESULT result = candidate->initialize(
            device,
            queue,
            std::move(history),
            current_destination_images,
            synthetic_destination_images,
            view_format,
            release_state,
            backend,
            nvidia_options,
            enable_nvidia_gpu_timing,
            generation_mode,
            allow_luke_guide_device_alias, defer_flow_resources, isolated_submission_queue);
        if (FAILED(result)) {
            return result;
        }
        candidate->copy_resources_retired=false;
        impl_ = std::move(candidate);
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_FAIL;
    }
}

HRESULT D3D12FrameSynthesizer::append_synthetic_destination(ID3D12Resource* image) noexcept {
    try {
        std::scoped_lock lock(mutex_);
        if (!impl_ || !image) return E_INVALIDARG;
        auto& s = *impl_;
        const auto desc = image->GetDesc();
        const auto duplicate = [image](const auto& destination) {
            return destination.resource.Get() == image;
        };
        if (!same_adapter(s.device.Get(), image) || !copy_compatible(s.image_description, desc) ||
            !(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) ||
            !compatible_view_format(desc.Format, s.view_format) ||
            std::any_of(s.current_destinations.begin(), s.current_destinations.end(), duplicate) ||
            std::any_of(s.synthetic_destinations.begin(), s.synthetic_destinations.end(), duplicate)) {
            return E_INVALIDARG;
        }
        const auto available = s.submission_available();
        if (FAILED(available)) return available;
        Impl::Destination destination{};
        destination.resource = image;
        s.synthetic_destinations.push_back(std::move(destination));
        auto previous_heap = std::move(s.rtv_heap);
        const auto previous_increment = s.rtv_increment;
        const auto previous_base = s.current_rtv_base;
        const auto result = s.create_rtv_heap(previous_heap->GetDesc().NodeMask);
        if (FAILED(result)) {
            s.rtv_heap = std::move(previous_heap);
            s.rtv_increment = previous_increment;
            s.current_rtv_base = previous_base;
            s.synthetic_destinations.pop_back();
        }
        return result;
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
      catch (...) { return E_FAIL; }
}

HRESULT D3D12FrameSynthesizer::reconfigure(D3D12OpticalFlowBackend backend,
    D3D12NvidiaOpticalFlowOptions options,
    D3D12FrameGenerationMode generation_mode) noexcept {
    try {
        std::scoped_lock lock(mutex_);
        if (!impl_) return E_UNEXPECTED;
        return replace_resources_locked(backend,options,generation_mode,
            impl_->flow_resources_deferred,false);
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
      catch (...) { return E_FAIL; }
}

HRESULT D3D12FrameSynthesizer::suspend_flow_resources() noexcept {
    try {
        std::scoped_lock lock(mutex_);
        if(!impl_)return E_UNEXPECTED;
        if(impl_->generation_mode!=D3D12FrameGenerationMode::ofxr)return S_FALSE;
        if(impl_->flow_resources_deferred)return S_OK;
        return replace_resources_locked(impl_->backend,impl_->nvidia_options,
            impl_->generation_mode,true,true);
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
      catch (...) { return E_FAIL; }
}

HRESULT D3D12FrameSynthesizer::resume_flow_resources() noexcept {
    try {
        std::scoped_lock lock(mutex_);
        return ensure_flow_resources_locked();
    } catch (const std::bad_alloc&) { return E_OUTOFMEMORY; }
      catch (...) { return E_FAIL; }
}

HRESULT D3D12FrameSynthesizer::replace_resources_locked(D3D12OpticalFlowBackend backend,
    D3D12NvidiaOpticalFlowOptions options,D3D12FrameGenerationMode generation_mode,
    bool defer_flow,bool preserve_completed_tickets) {
        if (!impl_) return E_UNEXPECTED;
        const HRESULT idle = impl_->wait_for_idle();
        if (FAILED(idle)) return idle; // never free pending GPU work
        // Preserve transport ownership, not the old method's working set. In
        // particular FFX/NVIDIA contexts can each be large at headset sizes;
        // constructing the replacement while retaining the drained provider
        // doubles the transient VRAM cost and can make an otherwise valid
        // switch fail. No submitted GPU work survives the idle proof above.
        auto device=impl_->device;
        auto queue=impl_->input_queue;
        auto history=impl_->history;
        const auto view_format=impl_->view_format;
        const auto release_state=impl_->release_state;
        const auto timing=impl_->requested_gpu_timing;
        const auto allow_alias=impl_->allow_luke_guide_device_alias;
        const auto isolated_queue=impl_->isolated_submission_queue;
        const auto completed_fence=preserve_completed_tickets?impl_->fence:ComPtr<ID3D12Fence>{};
        const auto next_fence=impl_->next_fence_value;
        const auto submitted_fence=impl_->last_submitted_fence_value;
        const auto synthetic_fence=impl_->last_synthetic_fence_value;
        std::vector<ComPtr<ID3D12Resource>> retained;
        std::vector<ID3D12Resource*> current, synthetic;
        retained.reserve(impl_->current_destinations.size()+impl_->synthetic_destinations.size());
        for (const auto& d : impl_->current_destinations) {
            retained.push_back(d.resource);current.push_back(d.resource.Get());
        }
        for (const auto& d : impl_->synthetic_destinations) {
            retained.push_back(d.resource);synthetic.push_back(d.resource.Get());
        }
        auto candidate = std::make_unique<Impl>();
        candidate->copy_resources_retired=true;
        impl_->copy_resources_retired=true;
        impl_.reset();
        const HRESULT result = candidate->initialize(device.Get(),queue.Get(),
            std::move(history),current,synthetic,view_format,release_state,
            backend,options,timing,generation_mode,allow_alias,defer_flow,isolated_queue);
        // A failed replacement remains explicitly uninitialized. The layer
        // reports the error and presents real frames; never retain a different
        // method's resources or advertise that old method as the new one.
        if (FAILED(result)) return result;
        if(preserve_completed_tickets) {
            candidate->fence=completed_fence;
            candidate->next_fence_value=next_fence;
            candidate->last_submitted_fence_value=submitted_fence;
            candidate->last_synthetic_fence_value=synthetic_fence;
        }
        candidate->copy_resources_retired=false;
        impl_ = std::move(candidate);
        return S_OK;
}

// Luke source transport only calls submit_copy; allocating another flow
// engine for that role wastes provider contexts and registered images per eye.
// Upgrade once when OFXR really primes, after old copy fences have retired.
HRESULT D3D12FrameSynthesizer::ensure_flow_resources_locked() {
    if(!impl_)return E_UNEXPECTED;
    if(impl_->rife || !impl_->flow_resources_deferred)return S_OK;
    // Only this engine's completed copy resources are being replaced. The
    // incoming history capture can be queued behind a publication gate: neither
    // drain that history nor append a global-queue drain behind that gate.
    const auto available=impl_->submission_available();if(available!=S_OK)return available;
    if(impl_->completion_unknown || impl_->previous.active() || impl_->untracked_source.active())return E_UNEXPECTED;
    std::vector<ID3D12Resource*> current,synthetic;
    for(const auto& d:impl_->current_destinations)current.push_back(d.resource.Get());
    for(const auto& d:impl_->synthetic_destinations)synthetic.push_back(d.resource.Get());
    auto candidate=std::make_unique<Impl>();
    // initialize only allocates/records; no command list has been submitted.
    // An unavailable provider must not drain the caller's gated capture queue
    // while destroying this unused candidate.
    candidate->copy_resources_retired=true;
    const auto result=candidate->initialize(impl_->device.Get(),impl_->input_queue.Get(),impl_->history,
        current,synthetic,impl_->view_format,impl_->release_state,impl_->backend,impl_->nvidia_options,
        impl_->requested_gpu_timing,impl_->generation_mode,impl_->allow_luke_guide_device_alias,false,impl_->isolated_submission_queue);
    bridge_flight_logger().event(BridgeFlightOperation::synthesis_initialize,result,0xAF053700ULL,
        static_cast<std::uint64_t>(impl_->backend),impl_->image_description.DepthOrArraySize);
    if(FAILED(result))return result;
    // Retained publication receipts can still refer to completed copy tickets.
    // Keep their fence identity and monotonic values across the lazy upgrade.
    candidate->copy_resources_retired=false;
    candidate->fence=impl_->fence;
    candidate->next_fence_value=impl_->next_fence_value;
    candidate->last_submitted_fence_value=impl_->last_submitted_fence_value;
    candidate->last_synthetic_fence_value=impl_->last_synthetic_fence_value;
    impl_->copy_resources_retired=true; // own fence proved all old copies complete
    impl_=std::move(candidate);return S_OK;
}

HRESULT D3D12FrameSynthesizer::submit_copy(
    const D3D12HistoryCaptureTicket& current,
    std::span<const D3D12ReprojectionView> current_source_views,
    std::uint32_t current_destination_index,
    D3D12FrameSynthesisTicket* ticket,
    bool preserve_temporal_anchor) noexcept {
    try {
        std::scoped_lock lock(mutex_);
        if (impl_ == nullptr) {
            if (ticket != nullptr) {
                *ticket = {};
            }
            return E_UNEXPECTED;
        }
        return impl_->submit_copy(current, current_source_views,
            current_destination_index, ticket, preserve_temporal_anchor);
    } catch (...) {
        if (ticket != nullptr) {
            *ticket = {};
        }
        return E_FAIL;
    }
}

HRESULT D3D12FrameSynthesizer::submit_prime(
    const D3D12HistoryCaptureTicket& current,
    std::span<const D3D12ReprojectionView> current_source_views,
    std::uint32_t current_destination_index,
    D3D12FrameSynthesisTicket* ticket,
    std::shared_ptr<const DlssMotionVectorSet> motion_vectors,
    D3D12PresentationTransform presentation_transform) noexcept {
    try {
        std::scoped_lock lock(mutex_);
        if (impl_ == nullptr) {
            if (ticket != nullptr) {
                *ticket = {};
            }
            return E_UNEXPECTED;
        }
        const auto resources=ensure_flow_resources_locked();
        if(FAILED(resources)){if(ticket)*ticket={};return resources;}
        return impl_->submit_prime(
            current,
            current_source_views,
            current_destination_index,
            ticket,
            std::move(motion_vectors),
            std::move(presentation_transform));
    } catch (...) {
        if (ticket != nullptr) {
            *ticket = {};
        }
        return E_FAIL;
    }
}

bool D3D12FrameSynthesizer::can_pair_fsr(std::shared_ptr<const DlssMotionVectorSet> current) const noexcept {
    std::scoped_lock lock(mutex_);
    if (!impl_ || !impl_->previous.active()) return false;
    Impl::RollingSource next{};
    next.motion_vectors = guides_in_slice_order(std::move(current),
        std::span(impl_->previous.views.data(), impl_->previous.view_count));
    const UINT expected_guide_eyes = std::min<UINT>(
        std::max<UINT>(impl_->image_description.DepthOrArraySize,
                       impl_->previous.view_count),
        kDlssMotionVectorEyeCount);
    if (!impl_->valid_game_motion_pair(
            impl_->previous, next, expected_guide_eyes)) return false;
    for (UINT eye = 0; eye < next.motion_vectors->eye_count; ++eye) {
        const auto& guide = next.motion_vectors->eyes[eye];
        if (!guide->depth || !impl_->compatible_game_motion_resource(*guide, guide->depth.Get()) ||
            !guide->depth_width || !guide->depth_height || !guide->motion_width ||
            !guide->motion_height) return false;
    }
    return true;
}

bool D3D12FrameSynthesizer::has_capture_gap(const D3D12HistoryCaptureTicket& current) const noexcept {
    std::scoped_lock lock(mutex_);
    return impl_ && impl_->previous.active() && current.fence_value != 0 &&
        current.serial > impl_->previous.ticket.serial &&
        current.serial - impl_->previous.ticket.serial > 1;
}

HRESULT D3D12FrameSynthesizer::submit_pair(
    const D3D12HistoryCaptureTicket& current,
    std::span<const D3D12ReprojectionView> current_source_views,
    std::span<const D3D12ReprojectionView> synthetic_target_views,
    std::uint32_t synthetic_destination_index,
    std::uint32_t current_destination_index,
    D3D12FrameSynthesisTicket* ticket,
    std::optional<OverlayPlacement> debug_marker,
    std::shared_ptr<const DlssMotionVectorSet> motion_vectors,
    bool defer_current_copy,
    float interpolation_fraction,
    D3D12PresentationTransform presentation_transform,
    std::optional<D3D12ExtraSynthetic> extra_synthetic,
    bool allow_synthetic_camera, unsigned ofr_fresh_mask, bool current_output_unused, bool split_aer_first,
    bool separate_synthetic_ready, bool allow_queued_fidelity_pair, bool defer_extra_reuse) noexcept {
    try {
        std::scoped_lock lock(mutex_);
        if (impl_ == nullptr) {
            if (ticket != nullptr) {
                *ticket = {};
            }
            return E_UNEXPECTED;
        }
        // A deferred copy engine has no temporal anchor: only a real prime
        // may upgrade it. Invalid pair calls must not allocate a flow engine.
        if(impl_->flow_resources_deferred){if(ticket)*ticket={};return E_INVALIDARG;}
        impl_->flat_panel=flat_panel_.load(std::memory_order_relaxed);
        return impl_->submit_pair(
            current,
            current_source_views,
            synthetic_target_views,
            synthetic_destination_index,
            current_destination_index,
            ticket,
            debug_marker,
            std::move(motion_vectors),
            defer_current_copy,
            interpolation_fraction,
            std::move(presentation_transform), extra_synthetic, allow_synthetic_camera, ofr_fresh_mask,current_output_unused,split_aer_first,
            separate_synthetic_ready,allow_queued_fidelity_pair,defer_extra_reuse);
    } catch (...) {
        if (ticket != nullptr) {
            *ticket = {};
        }
        return E_FAIL;
    }
}

void D3D12FrameSynthesizer::set_flat_panel(bool enabled) noexcept {
    flat_panel_.store(enabled,std::memory_order_relaxed);
}

HRESULT D3D12FrameSynthesizer::flush_current_copy(
    ID3D12CommandQueue* consumer_queue) noexcept {
    try {
        std::scoped_lock lock(mutex_);
        if (impl_ == nullptr) {
            return S_OK;
        }
        const HRESULT result = impl_->flush_pending_copy();
        // Now that the copy is on the queue, the value it will signal is a
        // value something is actually working towards, so a consumer can
        // wait on it without parking.
        if (SUCCEEDED(result) && consumer_queue != nullptr &&
            consumer_queue != impl_->queue.Get() &&
            impl_->fence != nullptr &&
            impl_->last_submitted_fence_value != 0) {
            static_cast<void>(consumer_queue->Wait(
                impl_->fence.Get(),
                impl_->last_submitted_fence_value));
        }
        return result;
    } catch (...) {
        return E_FAIL;
    }
}

HRESULT D3D12FrameSynthesizer::wait_submission_fence(
    ID3D12Fence* peer_fence,
    std::uint64_t peer_value) noexcept {
    try {
        std::scoped_lock lock(mutex_);
        if (impl_ == nullptr || peer_fence == nullptr || peer_value == 0 ||
            impl_->queue == nullptr || peer_fence == impl_->fence.Get() ||
            impl_->pending_copy_slot == Impl::kNoPendingCopy ||
            !impl_->synthesis_enabled) {
            return S_OK;
        }
        return impl_->queue->Wait(peer_fence, peer_value);
    } catch (...) {
        return E_FAIL;
    }
}

HRESULT D3D12FrameSynthesizer::discard_current_copy() noexcept {
    try {
        std::scoped_lock lock(mutex_);
        return impl_?impl_->discard_pending_copy():S_OK;
    } catch(...) { return E_FAIL; }
}

HRESULT D3D12FrameSynthesizer::retire_previous() noexcept {
    try {
        std::scoped_lock lock(mutex_);
        return impl_ == nullptr ? S_OK : impl_->retire_previous();
    } catch (...) {
        return E_FAIL;
    }
}

HRESULT D3D12FrameSynthesizer::wait_for_idle() noexcept {
    try {
        std::scoped_lock lock(mutex_);
        return impl_ == nullptr ? S_OK : impl_->wait_for_idle();
    } catch (...) {
        return E_FAIL;
    }
}

HRESULT D3D12FrameSynthesizer::wait_for_previous_submission(
    std::uint32_t timeout_milliseconds) noexcept {
    try {
        std::scoped_lock lock(mutex_);
        return impl_ == nullptr
            ? S_OK
            : impl_->wait_for_previous_submission(timeout_milliseconds);
    } catch (...) {
        return E_FAIL;
    }
}

HRESULT D3D12FrameSynthesizer::ticket_available(const D3D12FrameSynthesisTicket& ticket) noexcept {
    try {
        std::scoped_lock lock(mutex_);
        const auto value=ticket.synthetic_fence_value?ticket.synthetic_fence_value:ticket.fence_value;
        if(!impl_ || !impl_->fence || !value || value>impl_->last_submitted_fence_value) return E_INVALIDARG;
        const auto completed=impl_->fence->GetCompletedValue();
        if(completed==UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
        return completed>=value?S_OK:S_FALSE;
    } catch(...) { return E_FAIL; }
}

Microsoft::WRL::ComPtr<ID3D12CommandQueue> D3D12FrameSynthesizer::submission_queue() const noexcept {
    try {
        std::scoped_lock lock(mutex_);
        return impl_ ? impl_->queue : Microsoft::WRL::ComPtr<ID3D12CommandQueue>{};
    } catch (...) { return {}; }
}

Microsoft::WRL::ComPtr<ID3D12Fence> D3D12FrameSynthesizer::submission_fence(
    const D3D12FrameSynthesisTicket& ticket) noexcept {
    try {
        std::scoped_lock lock(mutex_);
        if(!impl_ || !impl_->fence || !ticket.fence_value ||
            ticket.fence_value>impl_->last_submitted_fence_value) return {};
        return impl_->fence;
    } catch(...) { return {}; }
}

Microsoft::WRL::ComPtr<ID3D12Fence> D3D12FrameSynthesizer::pending_submission_fence(
    std::uint64_t* value) const noexcept {
    try {
        std::scoped_lock lock(mutex_);
        if (value) *value = 0;
        if (!impl_ || !impl_->fence || !impl_->last_submitted_fence_value) return {};
        if (value) *value = impl_->last_submitted_fence_value;
        return impl_->fence;
    } catch (...) {
        if (value) *value = 0;
        return {};
    }
}

HRESULT D3D12FrameSynthesizer::previous_submission_available() noexcept {
    try {
        std::scoped_lock lock(mutex_);
        if (impl_ == nullptr) {
            return S_OK;
        }
        const HRESULT flush_result = impl_->flush_pending_copy();
        return FAILED(flush_result)
            ? flush_result
            : impl_->submission_available();
    } catch (...) {
        return E_FAIL;
    }
}



HRESULT D3D12FrameSynthesizer::consume_nvidia_gpu_timing(
    D3D12NvidiaGpuTiming* timing) noexcept {
    try {
        std::scoped_lock lock(mutex_);
        if (impl_ == nullptr) {
            if (timing != nullptr) {
                *timing = {};
            }
            return E_UNEXPECTED;
        }
        return impl_->consume_nvidia_gpu_timing(timing);
    } catch (...) {
        if (timing != nullptr) {
            *timing = {};
        }
        return E_FAIL;
    }
}

HRESULT D3D12FrameSynthesizer::synchronize_producer_queue(
    ID3D12CommandQueue* queue) noexcept {
    try {
        std::scoped_lock lock(mutex_);
        if (impl_ == nullptr || queue == nullptr) {
            return E_INVALIDARG;
        }
        // A suspended RIFE provider acquires its private queue lazily. Create
        // it before recording the producer receipt, otherwise that receipt
        // would apply only to the old transport queue.
        if(impl_->flow_resources_deferred && impl_->nvidia_options.rife_model>=0) {
            const auto ready=ensure_flow_resources_locked();
            if(FAILED(ready))return ready;
        }
        if (impl_->queue == nullptr || impl_->device == nullptr) {
            return E_UNEXPECTED;
        }
        // Same queue on both sides means the acquire already applies; the
        // signal and wait would be redundant rather than wrong.
        if (queue == impl_->queue.Get()) {
            return S_FALSE;
        }
        auto found=std::find_if(impl_->acquire_timelines.begin(),impl_->acquire_timelines.end(),
            [&](const auto& proof){return proof.producer.Get()==queue;});
        if(found==impl_->acquire_timelines.end()) {
            found=std::find_if(impl_->acquire_timelines.begin(),impl_->acquire_timelines.end(),
                [](const auto& proof){return !proof.producer;});
            if(found==impl_->acquire_timelines.end())return E_NOTIMPL;
            const auto created=impl_->device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(found->fence.GetAddressOf()));
            if(FAILED(created))return created;
            found->producer=queue;
        }
        if(found->next==UINT64_MAX)return E_UNEXPECTED;
        const std::uint64_t value = found->next;
        const HRESULT signal_result =
            queue->Signal(found->fence.Get(), value);
        if (FAILED(signal_result)) {
            return signal_result;
        }
        ++found->next;
        return impl_->rife && impl_->nvidia_options.rife_async ? S_OK : impl_->queue->Wait(found->fence.Get(), value);
    } catch (...) {
        return E_FAIL;
    }
}

HRESULT D3D12FrameSynthesizer::synchronize_consumer_queue(
    ID3D12CommandQueue* queue,
    const D3D12FrameSynthesisTicket& ticket) noexcept {
    try {
        std::scoped_lock lock(mutex_);
        if (impl_ == nullptr || queue == nullptr) {
            return E_INVALIDARG;
        }
        // The synthetic's value, never the pair's. fence_value is what the
        // deferred current copy will signal, and that copy is not submitted
        // until the presenter flushes it a display period later - so waiting
        // on it here parks the application's own queue for that whole window,
        // every frame, and the game cannot start rendering until it clears.
        const std::uint64_t value = ticket.synthetic_fence_value != 0
            ? ticket.synthetic_fence_value
            : ticket.fence_value;
        if (value == 0 || impl_->fence == nullptr) {
            return E_UNEXPECTED;
        }
        // Same queue on both sides means the submission is already ordered;
        // the wait would be redundant rather than wrong.
        if (queue == impl_->queue.Get()) {
            return impl_->rife && impl_->nvidia_options.rife_async ? E_INVALIDARG : S_FALSE;
        }
        return queue->Wait(impl_->fence.Get(), value);
    } catch (...) {
        return E_FAIL;
    }
}

void D3D12FrameSynthesizer::report_pending_submission() const noexcept {
    try {
        std::scoped_lock lock(mutex_);
        if (!impl_) return;
        auto& flight = bridge_flight_logger();
        const auto snapshot = [&](int kind, ID3D12Fence* fence, std::uint64_t required) {
            if (fence) flight.event(BridgeFlightOperation::gpu_fence_snapshot, kind,
                reinterpret_cast<std::uintptr_t>(fence), required, fence->GetCompletedValue());
        };
        snapshot(49301, impl_->fence.Get(), impl_->last_submitted_fence_value);
        snapshot(49302, impl_->nvidia_fence.Get(), impl_->last_nvidia_fence_value);
        snapshot(49303, impl_->previous.producer_fence.Get(), impl_->previous.ticket.fence_value);
        for(std::size_t i=0;i<impl_->acquire_timelines.size();++i) {
            const auto& proof=impl_->acquire_timelines[i];
            snapshot(49304+int(i),proof.fence.Get(),proof.next-1);
            if(proof.producer)flight.event(BridgeFlightOperation::gpu_fence_snapshot,49314+int(i),
                reinterpret_cast<std::uintptr_t>(proof.producer.Get()),reinterpret_cast<std::uintptr_t>(proof.fence.Get()),proof.next-1);
        }
        if (impl_->device) flight.event(BridgeFlightOperation::gpu_device_status,
            impl_->device->GetDeviceRemovedReason(), reinterpret_cast<std::uintptr_t>(impl_->queue.Get()),
            reinterpret_cast<std::uintptr_t>(impl_->device.Get()), 49300);
    } catch (...) { }
}

bool D3D12FrameSynthesizer::asynchronous_rife_enabled() const noexcept {
    try {
        std::scoped_lock lock(mutex_);
        return impl_ && impl_->rife && impl_->nvidia_options.rife_async && impl_->rife_thread.joinable();
    } catch (...) { return false; }
}

bool D3D12FrameSynthesizer::nvidia_shared_context_active() const noexcept {
    try {
        std::scoped_lock lock(mutex_);
        return impl_ && impl_->nvidia_shared_context;
    } catch (...) { return false; }
}

UINT D3D12FrameSynthesizer::nvidia_context_count() const noexcept {
    try {
        std::scoped_lock lock(mutex_);
        return impl_ ? impl_->nvidia_context_count : 0U;
    } catch (...) { return 0U; }
}

bool D3D12FrameSynthesizer::initialized() const noexcept {
    try {
        std::scoped_lock lock(mutex_);
        return impl_ != nullptr && impl_->synthesis_enabled;
    } catch (...) {
        return false;
    }
}

void set_hybrid_depth_search(bool enabled) noexcept {
    g_hybrid_depth_search.store(enabled, std::memory_order_relaxed);
}
bool hybrid_depth_search_enabled() noexcept {
    return g_hybrid_depth_search.load(std::memory_order_relaxed);
}
void set_hybrid_mouse_cursor_fix(bool enabled) noexcept {
    if (g_hybrid_mouse_cursor_fix.exchange(enabled, std::memory_order_relaxed) != enabled) {
        bridge_flight_logger().event(BridgeFlightOperation::embedded_configuration, 873,
            0x100000000ULL | (enabled ? 1U : 0U));
    }
}
bool hybrid_mouse_cursor_fix_enabled() noexcept {
    return g_hybrid_mouse_cursor_fix.load(std::memory_order_relaxed);
}
void set_hybrid_mouse_cursor_tuning(int sensitivity, int max_size, int tolerance, bool debug) noexcept {
    const int s = std::clamp(sensitivity, 0, 100);
    const int m = std::clamp(max_size, 1, 10);
    const int t = std::clamp(tolerance, 0, 100);
    const int ps = g_hybrid_mouse_cursor_sensitivity.exchange(s, std::memory_order_relaxed);
    const int pm = g_hybrid_mouse_cursor_max_size.exchange(m, std::memory_order_relaxed);
    const int pt = g_hybrid_mouse_cursor_tolerance.exchange(t, std::memory_order_relaxed);
    const bool pd = g_hybrid_mouse_cursor_debug.exchange(debug, std::memory_order_relaxed);
    if (ps != s || pm != m || pt != t || pd != debug) {
        bridge_flight_logger().event(BridgeFlightOperation::embedded_configuration, 873,
            0x100000000ULL | 4U,
            static_cast<std::uint64_t>(s) | (static_cast<std::uint64_t>(m) << 8U) |
                (static_cast<std::uint64_t>(t) << 16U) | (debug ? (1ULL << 24U) : 0ULL));
    }
}
int hybrid_mouse_cursor_sensitivity() noexcept {
    return g_hybrid_mouse_cursor_sensitivity.load(std::memory_order_relaxed);
}
int hybrid_mouse_cursor_max_size() noexcept {
    return g_hybrid_mouse_cursor_max_size.load(std::memory_order_relaxed);
}
int hybrid_mouse_cursor_tolerance() noexcept {
    return g_hybrid_mouse_cursor_tolerance.load(std::memory_order_relaxed);
}
bool hybrid_mouse_cursor_debug() noexcept {
    return g_hybrid_mouse_cursor_debug.load(std::memory_order_relaxed);
}
void set_hybrid_hud_fix(bool enabled) noexcept {
    // 871 at each change: a 1 on, 0 off.
    if (g_hybrid_hud_fix.exchange(enabled, std::memory_order_relaxed) != enabled) {
        bridge_flight_logger().event(BridgeFlightOperation::embedded_configuration, 871, enabled ? 1U : 0U);
    }
}
bool hybrid_hud_fix_enabled() noexcept {
    return g_hybrid_hud_fix.load(std::memory_order_relaxed);
}
void set_hybrid_hud_tuning(int strength, int margin) noexcept {
    const int clamped_strength = std::clamp(strength, 0, 100);
    const int clamped_margin = std::clamp(margin, 0, 3);
    const int prev_strength = g_hybrid_hud_strength.exchange(clamped_strength, std::memory_order_relaxed);
    const int prev_margin = g_hybrid_hud_margin.exchange(clamped_margin, std::memory_order_relaxed);
    if (prev_strength != clamped_strength || prev_margin != clamped_margin) {
        bridge_flight_logger().event(
            BridgeFlightOperation::embedded_configuration, 871,
            2U | (static_cast<std::uint64_t>(clamped_strength) << 8U) |
                (static_cast<std::uint64_t>(clamped_margin) << 16U));
    }
}
int hybrid_hud_strength() noexcept {
    return g_hybrid_hud_strength.load(std::memory_order_relaxed);
}
int hybrid_hud_margin() noexcept {
    return g_hybrid_hud_margin.load(std::memory_order_relaxed);
}

}  // namespace xrfg
