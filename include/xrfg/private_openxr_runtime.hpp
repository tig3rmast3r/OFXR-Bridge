#pragma once

#include <memory>
#include <vector>
#include <optional>
#include <functional>
#include <cstdint>
#include <windows.h>
#include <d3d11_4.h>
#include <d3d12.h>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include "xrfg/private_output_distributor.hpp"
#include "xrfg/independent_pacing.hpp"

namespace xrfg {
struct InterfaceDeliveryReceipt;
// Djules df029629 / V417: these errors reject one frame's contents, not the
// session. The presenter and the private consumer drop that frame and go on.
[[nodiscard]] constexpr bool frame_content_refused(XrResult result) noexcept {
    return result==XR_ERROR_LAYER_INVALID || result==XR_ERROR_LAYER_LIMIT_EXCEEDED ||
           result==XR_ERROR_SWAPCHAIN_RECT_INVALID || result==XR_ERROR_POSE_INVALID;
}
// About a second of consecutive refusals is a fault, not one bad frame: the
// consumer latches it so the session fails visibly instead of showing a stuck
// image while the application still sees every End succeed.
inline constexpr unsigned kPrivateRefusedFrameLimit=90;
// Downstream functions are the REAL runtime, never the layer intercepts.
struct PrivateRuntimeDispatch {
    XrInstance instance{};
    XrSession session{};
    PFN_xrWaitFrame wait{};
    PFN_xrBeginFrame begin{};
    PFN_xrEndFrame end{};
    PFN_xrCreateSwapchain create{};
    PFN_xrDestroySwapchain destroy{};
    PFN_xrEnumerateSwapchainImages enumerate{};
    PFN_xrAcquireSwapchainImage acquire{};
    PFN_xrWaitSwapchainImage wait_image{};
    PFN_xrReleaseSwapchainImage release{};
    PFN_xrConvertTimeToWin32PerformanceCounterKHR to_qpc{};
};

// SteamVR Begin/End and image release belong to the consumer; one independent
// Wait worker prepares the next runtime clock. All application/generator
// images are private, with leases (not copies) transferred at virtual EndFrame.
// Source read leases end only after the copy GPU fence completes. Real target
// ownership and FIFO credits remain until native End; source generations prevent
// a rewritten private image from reusing an older prepared copy.
// A preparer owns real acquisition and copy submission. The physical frame
// thread releases the FIFO head when the native binding can safely consume it.
// The next image may be acquired/waited/copied while an older RELEASED image
// is presented, but stays unreleased until its own EndFrame can capture it.
// This retains last-released image semantics without additional XR swapchains.
// Native D3D11 and D3D12 are supported; existing Vulkan/D3D11 translation binds
// D3D12 below this endpoint and therefore uses the identical D3D12 transport.
enum class IndependentD3D11Copy { synchronous, deferred_completion, binding_context };

class PrivateOpenXrRuntime final {
public:
    struct Options {
        PrivateRuntimeDispatch real;
        ID3D12Device* device12{};
        ID3D12CommandQueue* queue12{}; // the actual runtime binding queue
        ID3D12CommandQueue* producer_queue12{}; // private writes, never future work on queue12
        ID3D12CommandQueue* fg_copy_queue12{}; // optional HIGH-priority copy queue for FG-ON final copies
        ID3D11Device* device11{};
        ID3D11DeviceContext* context11{};
        // Native D11 runtime/copies may use a separate device on the same
        // adapter. Virtual app images and release readiness stay on device11.
        ID3D11Device* delivery_device11{};
        ID3D11DeviceContext* delivery_context11{};
        std::size_t capacity{2}; // requested; native SteamVR Director keeps at least3 credits
        std::function<std::int64_t()> physical_period;
        // Cached physical vsync only. Must not call a runtime, lock an observer
        // or wait from the consumer. Empty until the session clock is known.
        std::function<std::optional<PrivatePhysicalClock>()> physical_clock;
        std::function<bool()> trace_enabled;
        // stage: 1 accepted, 2 accepted by real runtime, -1 failed; sequence,
        // QPC ns and accumulated phase displacement (not a latency meter).
        // Stage3 instead carries submitted and raw predicted XR displayTime.
        // Stages4/5: preparer source GPU ready / real image copy complete,
        // Stage5 still reports GPU completion when the presenter can hand off
        // earlier. Stage90 then records submission on the native binding queue
        // (packet, QPC ns, fence value), stage91 its native swapchain and index.
        // Stages7/6: saved real Wait entry/return (overlaps preparation, emitted
        // when the ready packet is known). Stage8: saved handoff edge
        // after the residual wait/copy, emitted after real End to keep the edge
        // free of diagnostic work. QPC ns, c=0. Stage3 runs in the early window.
        // Stage10: input readiness before the real-chain preparation gate;
        // c=1 fence completion observed, c=0 acceptance lower bound when
        // already complete at dequeue. Stage11: underrun refill, QPC ns and
        // exact margin retained after the late frame for subsequent deliveries.
        // A real-chain backlog never triggers a refill.
        // Stages12/13/14: targets acquired/waited, copy submitted/signalled,
        // and copy-fence completion observed. F9-only CPU QPC observations,
        // not GPU execution timestamps. The consumer releases before native End.
        // Stages15/16: release entry QPC/duration, Begin-complete QPC/next
        // native-entry budget. Optional CPU observations, never GPU queries.
        // Stage17: exact native-margin deficit retained in the output phase.
        // Stage18: native Wait entry QPC and worker thread ID; a is the
        // per-start accepted-input ordinal (0 for the seed), not packet ID.
        // V593: ordinal0 also identifies unsubmitted native-clock renewals.
        // Stage23: packet ID, expired raw prediction converted to QPC, planned
        // handoff QPC. Stage24: final raw prediction QPC and renewed-cycle count.
        // Renewals keep the same owned packet; only the old native Begin is
        // discarded through OpenXR's XR_FRAME_DISCARDED transition, without End.
        // Stage25: one preventive native-window renewal, raw prediction QPC
        // and required display-edge+guard coverage (V651). This is bounded to one
        // attempt per packet, separate from expired-cycle recovery. A still-current
        // replacement may retain a shorter horizon; never spin for that preference.
        // Stage46: reserved native gate QPC and ordinal; a just-opened gate
        // may precede the actual entry reported by stage7.
        // Stage47: witnessed blocking native gate QPC/cost.48: cost/zero lookahead.
        // Emitted after Begin, not on the timed native End edge.
        // Stage35: buffered FIFO-head release entry/return before native Begin, b/c.
        // Stage33: real Begin entry/return QPC in b/c; emitted after the packet is known.
        // Stage32: diagnostic GPU copy start/end calibrated to QPC ns, b/c.
        // No extra submission or wait; read after the existing copy fence.
        // Stage31: buffered intended handoff QPC, c=ready lead at that deadline.
        // Stage27: allocation-only publication mapping; source handle in a,
        // virtual output handle in b and native sink in c (not QPC times).
        // Stage26: source read leases released after completed copy; packet ID,
        // QPC ns and lease count. This does not retire real targets or FIFO credits.
        std::function<void(int,std::uint64_t,std::int64_t,std::int64_t)> trace;
        std::function<void(std::int64_t)> accepted_output; // optional native End success, never enqueue
        std::function<unsigned()> independent_buffer; // optional fixture override; production uses automatic 4-refresh ceiling
        bool independent_pacing{}; // dedicated common consumer; ignores legacy clocks/reserves
        bool release_on_binding_queue_submit{}; // queue12 is the actual native D3D12 binding
        // Guided generators may become ready late inside an already granted
        // native window. Its final EndFrame guard and deadline stay unchanged.
        std::function<bool()> late_guided_readiness;
        bool pipeline_d11_pair_copies{}; // Independent pairs on the native D3D11 endpoint
        bool release_on_d11_binding_submit{}; // delivery_context11 is the bound device's immediate context
        bool director_enabled{true}; // false: ordered native-runtime paced bypass
        // SteamVR only. Framework capacity3 enables its adaptive timing reserve.
        // Native Director: Normal3, Buffer4, with the same near-refresh reserve learner.
        bool adaptive_buffer{};
        // SteamVR frame consumer: keep raw native timing, no CPU slot grid.
        bool native_frame_contract{};
        // One qualified future Wait at physical refresh; normal below it.
        bool native_adaptive_wait_lookahead{};
        // Production SteamVR trial: native policy is Director-only. Framework
        // retains the V819 consumer, including its original Buffer behaviour.
        bool native_director_only{};
        // RIFE: acquire a native cycle only after the FIFO head's GPU copy
        // completed. Ordinary OFXR keeps its existing overlap/admission.
        bool native_wait_for_prepared{};
        bool native_rife_handoff{}; // learn native running-start phase; no assumed scanout offset
        bool native_aer_optical_handoff{}; // one AER optical packet per physical period
        // Luke D11/SteamVR only. Freeze image readiness at Release, not after
        // newer game commands at End. Admission/work budget is selected separately.
        bool d11_release_readiness{};
        bool clean_bypass{}; // all image effects off: preserve native delivery without optional retiming
        // Share each eligible application color swapchain's native sink across
        // both real and generated publication lanes so OFXR adds zero native sinks.
        bool share_source_native_sink{};
        // Runtimes such as Pimax OpenXR and Somnium VR1 recycle or reject
        // xrEndFrame (XR_ERROR_CALL_ORDER_INVALID) if Acquire runs before
        // EndFrame consumes the just-released shared image. Hold
        // endpoint.pending_target until retire() (after real.end() returns)
        // and skip early head release.
        bool hold_shared_sink_until_end{};
        bool steamvr_runtime{};
        bool virtual_desktop_runtime{};
        bool pimax_runtime{};
        bool strandxr_runtime{};
        bool oculus_runtime{};
    };
    explicit PrivateOpenXrRuntime(Options);
    ~PrivateOpenXrRuntime();
    PrivateOpenXrRuntime(const PrivateOpenXrRuntime&)=delete;
    PrivateOpenXrRuntime& operator=(const PrivateOpenXrRuntime&)=delete;
    HRESULT initialize();
    // Last step initialize() reached: 1 options, 2-3 fences, 4 allocator,
    // 5 command list, 6 close, 7 D3D12 done, 8 D3D11.
    [[nodiscard]] int initialize_step() const noexcept;
    XrResult start(); // after successful real xrBeginSession
    void stop(bool destroying=false); // wakes producers; consumer closes/joins native Wait; drains GPU reads
    XrResult drain();
    // Drain accepted packets and change only final delivery policy. Session,
    // native binding, private images and worker ownership remain unchanged.
    XrResult set_director_enabled(bool);
    // Legacy optical credits retire only after native End; Independent ignores this API.
    void tag_next_end_for_source_batch(bool tracked,std::int64_t first_target=0) noexcept;
    void set_output_start_observer(std::function<void(std::int64_t)>);
    void set_output_retirement_observer(std::function<void(std::int64_t,std::int64_t,std::int64_t,std::int64_t)>);
    void set_clean_bypass(bool);
    [[nodiscard]] bool clean_bypass_enabled() const noexcept;
    void set_passthrough_admission(bool);
    [[nodiscard]] bool passthrough_admission_enabled() const noexcept;
    // Admission only: virtual callers retain their presenter's Wait/Begin owner.
    XrResult wait_for_clean_admission();
    void set_ready_clock(bool) noexcept;
    void set_rife_handoff(bool) noexcept; // SteamVR RIFE physical phase; no effect on other generators
    void set_aer_optical_handoff(bool) noexcept;
    [[nodiscard]] bool ready_clock_enabled() const noexcept;
    XrResult set_buffer_capacity(std::size_t,bool stabilization_active=true,bool reset_learning=false);
    [[nodiscard]] std::size_t buffer_capacity() const noexcept;
    struct IndependentLoad {std::size_t pending{};std::int64_t reserve{},period{};std::uint64_t expired{};std::int64_t cycle_ns{};
        std::size_t prepared{};std::int64_t ready_residence{};std::uint64_t delivered{},idle{};
        IndependentPairHead pair_head{};std::uint64_t starved{};bool runtime_half_rate{};std::uint64_t severe_starved{};};
    [[nodiscard]] IndependentLoad independent_load() const;
    [[nodiscard]] std::int64_t consume_wait_boundary_slew_ns() noexcept;
    // One-off generator construction is not recurring source lateness. Expire
    // affected outputs normally, but exclude their source batch from training.
    void finish_generation_initialization() noexcept;
    [[nodiscard]] bool director_enabled() const noexcept;
    XrResult wait_frame(const XrFrameWaitInfo*, XrFrameState*);
    XrResult predict_frame(XrFrameState*); // upper virtual application clock
    XrResult begin_frame(const XrFrameBeginInfo*);
    // Close a virtual application cycle without accepting new image content.
    // No native frame is owned by that virtual Begin; the physical consumer
    // retains its last coherent image until another fresh packet arrives.
    XrResult discard_virtual_frame();
    XrResult end_frame(const XrFrameEndInfo*,
        const std::shared_ptr<InterfaceDeliveryReceipt>& delivery={});
    // Same-thread RAII admission. Reserve before taking an optional overlay's
    // resource mutex; compose/own the frame only after a credit is available.
    // Cancellation participates in drain/stop and never owns application pixels.
    struct EndFrameReservation;
    XrResult reserve_end_frame(std::shared_ptr<EndFrameReservation>&);
    XrResult end_frame_reserved(const XrFrameEndInfo*,
        const std::shared_ptr<InterfaceDeliveryReceipt>&,
        const std::shared_ptr<EndFrameReservation>&);
    // The next end_frame shows content rendered for the same instant as the
    // previous one (UEVR AFR under OSR: both frames of a pair use one head
    // pose). SteamVR reprojects a frame from the pose it predicted for the
    // frame's display time, not from the submitted view poses, so that frame
    // is submitted for the previous frame's slot time; a slot apart, the two
    // would be rotated from poses a period apart and double under head
    // rotation. Native-paced (non-director) delivery only.
    void pair_next_end_with_previous() noexcept;
    // The next end_frame's content was rendered (or relocated) for the head
    // pose at that time: the native End carries that display time, so the
    // runtime reprojects the frame from the pose it was made for even when it
    // reaches a later slot than planned. Native-paced and Independent delivery.
    void set_next_end_content_time(XrTime time) noexcept;
    void set_next_independent_deadline(std::int64_t,bool phase_head=false,
        IndependentRecoveryTiming recovery={},
        IndependentD3D11Copy d11_copy=IndependentD3D11Copy::synchronous,
        std::uint64_t source_sequence=0) noexcept;
    // The last native delivery slot (0 before the first). Independent delivery
    // exposes its actual native prediction here, separately from the OSR
    // content timestamp carried by End, so OSR's grid stays tied to the runtime.
    struct NativeSlotAnchor {
        XrTime last_display_time{};
        XrTime last_delivered_time{};
        std::size_t pending{};
    };
    [[nodiscard]] XrTime last_native_display_time() const noexcept;
    [[nodiscard]] NativeSlotAnchor native_slot_anchor() const noexcept;
    XrResult create_swapchain(const XrSwapchainCreateInfo*, XrSwapchain*,
        D3D12_RESOURCE_STATES image_state=D3D12_RESOURCE_STATE_RENDER_TARGET,
        std::uint32_t image_count=3,
        // Internal generated outputs only: compatible rings of one source eye
        // share a native sink; the producer handle/images remain independent.
        XrSwapchain publication_source=XR_NULL_HANDLE,
        // Internal generated D11 outputs only. A confirmed owner can supply
        // one shared backing for D11 publication and D12 synthesis; the native
        // XR sink and every other output still retain independent allocations.
        ID3D12Device* d11_output_owner=nullptr,
        // Independent only: keep generated and real native publications
        // separate so either can be prepared while its peer awaits delivery.
        unsigned publication_lane=0,
        // Bridged direct-path color only: allocate private D3D12 images with
        // HEAP_FLAG_SHARED + ALLOW_SIMULTANEOUS_ACCESS in COMMON state so the
        // D3D11/Vulkan bridge can adopt them directly with zero extra textures.
        bool shared_simultaneous=false,
        // Independent D3D12 depth only: shrink the unused real runtime sink to
        // 1x1 while keeping app-visible private depth images at full size.
        bool native_1x1_sink=false,
        // Pooled D3D12 current output only: allocate 0 private backing textures
        // and publish external history resources via release_external_image12.
        bool external_backing=false);
    // Optional UI construction owns a new, unpublished chain. Native creation
    // and texture allocation must not hold the delivery/Wait-result mutex.
    XrResult create_optional_swapchain(const XrSwapchainCreateInfo*,XrSwapchain*);
    // Unpublished generator construction may allocate outside the delivery
    // mutex. Existing publication pools remain pinned until commit/cancel.
    XrResult create_background_swapchain(const XrSwapchainCreateInfo*,XrSwapchain*,
        D3D12_RESOURCE_STATES,std::uint32_t,XrSwapchain,unsigned publication_lane=0,
        bool external_backing=false);
    XrResult destroy_swapchain(XrSwapchain);
    // Optional UI retirement: busy readers/consumers leave the chain intact
    // and return XR_ERROR_CALL_ORDER_INVALID for a later frame-thread retry.
    XrResult try_destroy_swapchain(XrSwapchain);
    XrResult enumerate_images(XrSwapchain,std::uint32_t,std::uint32_t*,XrSwapchainImageBaseHeader*);
    XrResult acquire_image(XrSwapchain,const XrSwapchainImageAcquireInfo*,std::uint32_t*);
    // Same ownership checks, with no wait or mutation when every eligible
    // image is still read by an earlier packet. Busy is XR_TIMEOUT_EXPIRED.
    XrResult try_acquire_image(XrSwapchain,const XrSwapchainImageAcquireInfo*,std::uint32_t*);
    XrResult wait_image(XrSwapchain,const XrSwapchainImageWaitInfo*);
    XrResult release_image(XrSwapchain,const XrSwapchainImageReleaseInfo*);
    // Independent D12 output: exact resource + CPU-observed synthesis fence.
    // The consumer must not append readiness behind later application work.
    XrResult release_completed_image12(XrSwapchain,const XrSwapchainImageReleaseInfo*,
        std::uint32_t index,ID3D12Resource*,ID3D12Fence*,std::uint64_t value);
    // Independent D12 external-backing output (direct history publication):
    // binds a pinned COMMON-state history texture directly to this virtual slot
    // and retains `keepalive` until the runtime copy fence completes.
    XrResult release_external_image12(XrSwapchain,const XrSwapchainImageReleaseInfo*,
        std::uint32_t index,ID3D12Resource*,ID3D12Fence*,std::uint64_t value,
        std::shared_ptr<void> keepalive);
    // Completion proof for the EXACT acquired output; never a guessed serial.
    // Caller already CPU-observed this publication's fence. Unproven/foreign
    // images still go through release_image and its original-context marker.
    XrResult release_completed_image(XrSwapchain,const XrSwapchainImageReleaseInfo*,
        std::uint32_t index,ID3D11Texture2D* published_image,ID3D12Fence*,std::uint64_t value);
    // Exact queued D11 publication. Keep its immutable fence/texture identity;
    // preparation waits it before copying, without blocking the producer or
    // inheriting later work from the application's immediate context.
    XrResult release_queued_image(XrSwapchain,const XrSwapchainImageReleaseInfo*,
        std::uint32_t index,ID3D11Texture2D* published_image,ID3D12Fence*,std::uint64_t value);
    [[nodiscard]] bool owns(XrSwapchain) const;
    struct SwapchainMapping { XrSwapchain handle{}, native{}; };
    // CPU-only inventory; busy transport returns no partial snapshot.
    [[nodiscard]] std::optional<std::vector<SwapchainMapping>> native_swapchain_mapping() const;
    struct FailureDiagnostic { XrResult result{XR_SUCCESS}; const char* site{}; };
    [[nodiscard]] FailureDiagnostic last_failure() const noexcept;
private:
    XrResult create_swapchain_impl(const XrSwapchainCreateInfo*,XrSwapchain*,
        D3D12_RESOURCE_STATES,std::uint32_t,XrSwapchain,ID3D12Device*,unsigned,bool optional,bool background=false,
        bool shared_simultaneous=false,bool native_1x1_sink=false,bool external_backing=false);
    XrResult destroy_swapchain_impl(XrSwapchain,bool blocking);
    XrResult acquire_image_impl(XrSwapchain,const XrSwapchainImageAcquireInfo*,std::uint32_t*,bool blocking);
    struct Impl;
    std::shared_ptr<Impl> impl_;
};
} // namespace xrfg
