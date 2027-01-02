#pragma once
#include "xrfg/d3d12_frame_synthesizer.hpp"
#include "xrfg/rife_compile_progress.hpp"

namespace xrfg {
struct RifeMemoryStatus {
    std::uint64_t updated_ms{}, private_bytes{}, reserved_bytes{};
    std::uint32_t process_id{};
    bool active{}, valid{};
};
// Nonblocking cached telemetry; idle workers sample on a background CPU thread.
// Active inference may also provide a receipt. Neither path adds a GPU fence.
RifeMemoryStatus rife_memory_for_adapter(LUID adapter,bool request) noexcept;
struct RifeExecutionStatus {
    std::uint64_t updated_ms{};
    bool active{}, optimizing{}, tensorrt{};
    unsigned error{}; // 0 none, 1 timeout, 2 unavailable, 3 other optimization failure
    bool vulkan{};
    RifeCompileProgress compile{};
    bool airframe{};
};
// CPU-only cached worker receipts, independent of logging and memory sampling.
RifeExecutionStatus rife_execution_status() noexcept;
void set_rife_anti_shimmer(int mode) noexcept;
[[nodiscard]] int rife_anti_shimmer_mode() noexcept;
[[nodiscard]] inline bool rife_anti_shimmer_enabled() noexcept { return rife_anti_shimmer_mode() > 0; }
// Experimental portable-Python generator. Owns no XR objects or pacing policy.
// The caller queues both producer receipts before generate(). The only CPU
// synchronization is with this worker's exact GPU transactions, never a game tail.
class D3D12Rife {
public:
    // queue_ordered is only for callers publishing an exact completion fence on
    // this same queue. Inputs/outputs remain retained until GPU retirement.
    enum class Completion { wait, queue_ordered };
    struct Timing {ID3D12QueryHeap* queries{};ID3D12Resource* readback{};UINT base{};bool first{true},last{true};ID3D12QueryHeap* input_queries{};};
    D3D12Rife();
    ~D3D12Rife();
    HRESULT initialize(ID3D12Device*, ID3D12CommandQueue*, DXGI_FORMAT, int model, float scale, bool legacy=false) noexcept;
    struct MotionGuide {
        ID3D12Resource* resource{};
        DXGI_FORMAT format{DXGI_FORMAT_UNKNOWN};
        UINT array_slice{};
        D3D12_RESOURCE_STATES resource_state{D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE};
        std::array<float,4> output_rect{};
        std::array<float,4> sample_rect{};
        std::array<float,2> scale{};
        std::array<float,2> jitter_delta{};
    };
    HRESULT generate(ID3D12Resource* a, ID3D12Resource* b, ID3D12Resource* output,
        std::span<const D3D12ReprojectionView> av, std::span<const D3D12ReprojectionView> bv,
        std::span<const D3D12ReprojectionView> target,
        std::span<const std::array<float,4>> a_rotations,
        std::span<const std::array<float,4>> b_rotations,
        D3D12_RESOURCE_STATES output_state, float fraction=.5F, Timing timing={},
        Completion completion=Completion::wait,
        std::span<const MotionGuide> guides={},
        std::shared_ptr<const void> guide_owner={}) noexcept;
    struct Output {
        ID3D12Resource* image{};
        std::span<const D3D12ReprojectionView> views;
        std::span<const std::array<float,4>> a_rotations,b_rotations;
        float fraction{.5F};
        Timing timing{};
    };
    // Preserve every fractional camera, but pack all inputs, execute one CUDA
    // transaction, then compose all outputs. One exact pack/completion receipt.
    HRESULT generate_batch(ID3D12Resource* a,ID3D12Resource* b,
        std::span<const D3D12ReprojectionView> av,std::span<const D3D12ReprojectionView> bv,
        std::span<const Output> outputs,D3D12_RESOURCE_STATES output_state,
        Completion completion=Completion::wait,
        std::span<const MotionGuide> guides={},
        std::shared_ptr<const void> guide_owner={}) noexcept;
private:
    HRESULT generate_impl(ID3D12Resource*,ID3D12Resource*,ID3D12Resource*,
        std::span<const D3D12ReprojectionView>,std::span<const D3D12ReprojectionView>,std::span<const D3D12ReprojectionView>,
        std::span<const std::array<float,4>>,std::span<const std::array<float,4>>,
        D3D12_RESOURCE_STATES,float,Timing,Completion,unsigned stage,
        std::span<const MotionGuide>,std::shared_ptr<const void>) noexcept;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
