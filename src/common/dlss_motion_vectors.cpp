#include "xrfg/dlss_motion_vectors.hpp"
#include "xrfg/dlss_input_region.hpp"
#include "xrfg/luke_camera_units.hpp"
#include "xrfg/luke_color_token.hpp"
#include "xrfg/luke_interleaved_history.hpp"
#include "xrfg/luke_motion_format.hpp"
#include "xrfg/two_frame_capture.hpp"
#include "xrfg/bridge_flight_logger.hpp"
#include "xrfg/d3d12_guide_ownership.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <iterator>
#include <map>
#include <mutex>
#include <numeric>
#include <unordered_map>
#include <vector>
#include <deque>

namespace xrfg {
namespace {
// Which of the queue-mismatch checks refused a guide (luke_afw_stage, result
// = site 1-9, a = 1195): logged when the site changes and every 256th time.
void log_queue_mismatch(std::uint32_t site) noexcept {
    static std::atomic_uint32_t last{}, repeats{};
    if (last.exchange(site, std::memory_order_relaxed) == site &&
        (repeats.fetch_add(1, std::memory_order_relaxed) & 255U) != 0) return;
    bridge_flight_logger().event(BridgeFlightOperation::luke_afw_stage, site, 1195);
}

using Microsoft::WRL::ComPtr;

constexpr std::uint64_t kMaximumStereoPublicationGap = 4;
constexpr std::size_t kSnapshotSlotCount = 16;
// Leave two protected slots free for producer/consumer overlap. Stored frames
// have no previous-guide chains: those pins are attached only to a resolved join.
// Keep exact delayed colors AND their N-1 guides: OFXR can make the color
// arrive 5-6 publications behind production. Retention is not a pacing delay;
// snapshots remain immutable and CPU/GPU readers still prevent slot reuse.
constexpr std::size_t kLukeOriginHistoryCount = kSnapshotSlotCount - 2;
// A delayed color can be six publications behind the latest guide and still
// needs its two preceding guides. Keep that entire window before growing.
constexpr std::uint64_t kRdr2RecentGuideCount = 9;
constexpr std::uint64_t kGuideOverflowIdlePublications = 120;
constexpr D3D12_RESOURCE_STATES kSnapshotReadState =
    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE |
    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;

struct SnapshotSlot {
    ComPtr<ID3D12Resource> resource;
    ComPtr<ID3D12Device> allocation_device;
    IUnknown* allocation_device_identity{}; // canonical weak identity, pinned by allocation_device
    std::shared_ptr<const DlssSnapshotAllocation> allocation;
    D3D12_RESOURCE_DESC description{};
    D3D12_RESOURCE_STATES state{D3D12_RESOURCE_STATE_COMMON};
    std::shared_ptr<DlssSnapshotRetention> retention;
    // Recording a copy is not submission. The original Execute callback
    // replaces this list with a fence receipt before reuse or retirement.
    ComPtr<ID3D12GraphicsCommandList> producer_command_list;
    IUnknown* producer_identity{}; // canonical weak identity, pinned by producer_command_list
    ComPtr<ID3D12Fence> producer_fence;
    std::uint64_t producer_fence_value{};
    std::uint64_t last_adaptive_publication{};
    std::uint64_t recording_token{}; // non-zero while unlocked D3D12 copy recording owns this slot
    bool producer_canceled{};
    bool writer_unknown{}; // actual Execute observed, but no trustworthy completion receipt
    bool submission_started{}; // pre-Execute quarantine awaiting its first post-Execute receipt
};

bool retain_luke_reset_origins() noexcept {
    // GTA can reset one native eye before XR consumes its preceding color.
    // Preserve only exact protected keys, with their original epochs; this
    // does not authorize joining a new camera across that reset boundary.
    static const bool gta=[] {
        wchar_t path[MAX_PATH]{};GetModuleFileNameW(nullptr,path,MAX_PATH);
        const auto* name=wcsrchr(path,L'\\');
        return !_wcsicmp(name?name+1:path,L"GTA5_Enhanced.exe");
    }();
    return gta;
}

struct StreamState {
    bool retain_reset_origins{retain_luke_reset_origins()};
    LukeCameraUnitCalibration camera_units;
    LukeSceneCameraUnitCalibration scene_camera_units;
    std::uint64_t epoch{1};
    std::uint64_t serial{};
    std::uint64_t first_publication{};
    float jitter_x{};
    float jitter_y{};
    std::shared_ptr<const DlssMotionVectorFrame> previous;
    std::shared_ptr<const DlssMotionVectorFrame> previous2;
    std::shared_ptr<const DlssMotionVectorFrame> latest;
    std::deque<std::shared_ptr<const DlssMotionVectorFrame>> luke_origin_history;
    // Used only by an explicitly requested output diagnostic. Normal FSR
    // consumes the bridge-owned final XR color and allocates no output ring.
    std::array<SnapshotSlot, kSnapshotSlotCount> output_snapshots;
    std::size_t next_output_snapshot{};
    std::array<SnapshotSlot, kSnapshotSlotCount> snapshots;
    std::size_t next_snapshot{};
    std::array<SnapshotSlot, kSnapshotSlotCount> depth_snapshots;
    std::size_t next_depth_snapshot{};
    ComPtr<ID3D12Fence> submission_fence;
    ComPtr<ID3D12Device> submission_fence_device;
    ComPtr<IUnknown> submission_fence_queue;
    std::uint64_t next_submission_fence_value{1};
};

struct Registry {
    // 0.2 V546: the measured eye order of two streams nothing else tells apart
    // (report_dlss_eye_order), by the pair's lower and higher stream.
    struct EyeOrder {
        // The pixels that favoured each stream as the left eye's.
        std::uint64_t lower_left_votes{};
        std::uint64_t higher_left_votes{};
        std::uint64_t measurements{};
        std::uint64_t left{};
    };
    std::map<std::pair<std::uint64_t, std::uint64_t>, EyeOrder> eye_orders;
    std::mutex mutex;
    std::unordered_map<std::uint64_t, StreamState> streams;
    // A retired stream must disappear from resolution immediately, but its
    // snapshot resources can still be referenced by command lists that have
    // only been recorded. Actual Execute/fence receipts or successful Reset
    // cancellation, plus consumer retirement, authorize their destruction.
    std::vector<StreamState> retired_streams;
    DlssMotionVectorStatistics statistics;
    // Tracking toggles and stream resets cannot reuse a color-carried key.
    std::uint64_t next_publication{1};
    // Unique monotonic reservation ID for slots whose D3D12 copy is recorded unlocked.
    std::uint64_t next_recording_token{1};
    // Unlike the six-guide history, this sequence survives every clear/epoch.
    LukeColorTokenAllocator color_origin_tokens;
};

Registry& registry() {
    static Registry value;
    return value;
}

std::atomic_bool g_tracking_enabled{false};
std::atomic_bool g_depth_capture_enabled{true};
std::atomic_bool g_retirement_pending{false};
std::atomic_uint64_t g_cancelable_snapshots{};
std::atomic_uint64_t g_pending_submission_receipts{};
std::atomic_bool g_submission_ever_started{};

bool writer_complete(const SnapshotSlot& slot) noexcept {
    if(slot.recording_token!=0)return false;
    if(!slot.resource)return true;
    if(slot.writer_unknown)return false;
    if(slot.producer_canceled)return true;
    if(slot.producer_command_list || !slot.producer_fence || !slot.producer_fence_value)return false;
    const auto completed=slot.producer_fence->GetCompletedValue();
    return completed!=UINT64_MAX && completed>=slot.producer_fence_value;
}

// A stale consumer can pin slots outside the fourteen-token lookup window.
// Keeping that whole window until AFTER the next publication can then prevent
// that publication forever. On pressure, forget only a registry-owned old key
// whose two snapshots have completed and have no CPU/GPU reader. Recent stream
// anchors and externally resolved frames remain pinned by their own ownership.
template <typename Eligible>
bool reclaim_luke_history_snapshot(StreamState& stream, Eligible eligible) noexcept {
    const auto available=[](const auto& slots,const auto& retention) {
        if(!retention || retention.use_count()!=2 || !retention->reusable())return false;
        return std::any_of(slots.begin(),slots.end(),[&](const auto& slot) {
            return slot.retention==retention && writer_complete(slot);
        });
    };
    for(auto it=stream.luke_origin_history.begin();it!=stream.luke_origin_history.end();++it) {
        const auto& frame=*it;
        if(frame.use_count()!=1 || !available(stream.snapshots,frame->motion_retention) ||
            (frame->depth && !available(stream.depth_snapshots,frame->depth_retention)) ||
            !eligible(*frame))continue;
        static std::atomic_uint64_t deadline{};
        const auto now=GetTickCount64();auto before=deadline.load(std::memory_order_relaxed);
        if(now>=before && deadline.compare_exchange_strong(before,now+1000,std::memory_order_relaxed))
            bridge_flight_logger().event(BridgeFlightOperation::luke_afw_stage,S_OK,1189,
                frame->color_origin_token,stream.luke_origin_history.size());
        stream.luke_origin_history.erase(it);
        return true;
    }
    return false;
}

bool reclaim_luke_history_snapshot(StreamState& stream) noexcept {
    return reclaim_luke_history_snapshot(stream, [](const DlssMotionVectorFrame&) { return true; });
}

void clear_frame_history(StreamState& stream) noexcept {
    stream.previous.reset();stream.previous2.reset();stream.latest.reset();
    stream.luke_origin_history.clear();
}

// Every retained allocation has its own actual writer proof. Consumer frame
// pins and AFW's GPU-read receipts independently prevent early destruction.
void collect_retired(Registry& registry) noexcept {
    for(auto& stream:registry.retired_streams) {
        clear_frame_history(stream);
        const auto trim=[](auto& slots) {
            for(auto& slot:slots)if(slot.resource && writer_complete(slot) &&
                (!slot.retention || (slot.retention.use_count()==1 && slot.retention->reusable())))
                slot=SnapshotSlot{};
        };
        trim(stream.output_snapshots);trim(stream.snapshots);trim(stream.depth_snapshots);
    }
    std::erase_if(registry.retired_streams,[](const auto& stream) {
        const auto empty=[](const auto& slots) {
            return std::none_of(slots.begin(),slots.end(),
                [](const auto& slot){return bool(slot.resource) || slot.recording_token!=0;});
        };
        return empty(stream.output_snapshots) && empty(stream.snapshots) && empty(stream.depth_snapshots);
    });
    g_retirement_pending.store(!registry.retired_streams.empty() ||
        (!g_tracking_enabled.load(std::memory_order_acquire) && !registry.streams.empty()),std::memory_order_release);
}

ComPtr<IUnknown> identity(IUnknown* object) noexcept {
    ComPtr<IUnknown> value;
    if (object != nullptr) {
        static_cast<void>(object->QueryInterface(IID_PPV_ARGS(value.GetAddressOf())));
    }
    return value;
}

bool same_identity(IUnknown* left, IUnknown* right) noexcept {
    const auto a = identity(left);
    const auto b = identity(right);
    return a && b && a.Get() == b.Get();
}

std::vector<ComPtr<IUnknown>> command_identities(std::uint32_t count,ID3D12CommandList* const* lists) {
    std::vector<ComPtr<IUnknown>> values;values.reserve(count);
    for(std::uint32_t index=0;index<count;++index)values.push_back(identity(lists[index]));
    return values;
}
bool contains_identity(const std::vector<ComPtr<IUnknown>>& values,IUnknown* value) noexcept {
    return value && std::any_of(values.begin(),values.end(),[&](const auto& candidate){return candidate.Get()==value;});
}

bool same_device(IUnknown* left, IUnknown* right) noexcept {
    if (left == nullptr || right == nullptr) return false;
    ComPtr<ID3D12DeviceChild> left_child;
    ComPtr<ID3D12DeviceChild> right_child;
    ComPtr<ID3D12Device> left_device;
    ComPtr<ID3D12Device> right_device;
    return SUCCEEDED(left->QueryInterface(IID_PPV_ARGS(left_child.GetAddressOf()))) &&
        SUCCEEDED(right->QueryInterface(IID_PPV_ARGS(right_child.GetAddressOf()))) &&
        SUCCEEDED(left_child->GetDevice(IID_PPV_ARGS(left_device.GetAddressOf()))) &&
        SUCCEEDED(right_child->GetDevice(IID_PPV_ARGS(right_device.GetAddressOf()))) &&
        same_identity(left_device.Get(), right_device.Get());
}

std::shared_ptr<const DlssMotionVectorFrame> protected_publication(
    const Registry& state, std::uint64_t publication) {
    std::shared_ptr<const DlssMotionVectorFrame> found;
    for (const auto& [id, stream] : state.streams)
        for (const auto& frame : stream.luke_origin_history)
            if (frame->publication == publication) {
                if (found || frame->stream != id ||
                    (!stream.retain_reset_origins && frame->epoch != stream.epoch)) return {};
                found = frame;
            }
    return found;
}

bool interleaved_frames(const DlssMotionVectorFrame& current,
    const std::shared_ptr<const DlssMotionVectorFrame>& middle,
    const std::shared_ptr<const DlssMotionVectorFrame>& older) {
    if (!middle || !older || !luke_interleaved_history_matches(dlss_native_camera_history(current),
            dlss_native_camera_history(*middle), dlss_native_camera_history(*older))) return false;
    // Protected keys and canonical allocation owners also agree. Keep every
    // original feature identity and its independent reset epoch unchanged.
    return older->color_origin_token &&
        std::uint64_t(older->color_origin_token) + 1 == middle->color_origin_token &&
        std::uint64_t(middle->color_origin_token) + 1 == current.color_origin_token &&
        same_identity(current.motion_snapshot_device.Get(), middle->motion_snapshot_device.Get()) &&
        same_identity(current.motion_snapshot_device.Get(), older->motion_snapshot_device.Get()) &&
        same_identity(current.producer_queue.Get(), middle->producer_queue.Get()) &&
        same_identity(current.producer_queue.Get(), older->producer_queue.Get());
}

// Which of a publication's checks fail, as bits (0 = valid). 1187's refusal
// record carries them: 1 a missing resource, zero size or non-finite scale or
// jitter; 2 output or vectors not 2D; 4 the output rectangle leaves its
// texture; 8 the vectors' does; 16 depth not 2D or of zero size; 32 the
// depth rectangle leaves its texture; 64 no positive frame time with depth;
// 128 non-finite camera planes with depth.
std::uint32_t invalid_bits(const DlssMotionVectorPublication& publication) noexcept {
    const auto& vulkan_output = publication.vulkan_output_extent;
    const bool native_marker = vulkan_output && vulkan_output->width && vulkan_output->height &&
        !publication.snapshot_output && !publication.direct_output_receipt;
    if (publication.stream == 0 || (!publication.output && !native_marker) ||
        publication.motion_vectors == nullptr ||
        publication.producer_queue == nullptr ||
        publication.producer_command_list == nullptr || publication.output_width == 0 ||
        publication.output_height == 0 || publication.motion_width == 0 ||
        publication.motion_height == 0 || !std::isfinite(publication.scale_x) ||
        !std::isfinite(publication.scale_y) || !std::isfinite(publication.jitter_x) ||
        !std::isfinite(publication.jitter_y) || (publication.osr_depth_alignment &&
            (!std::isfinite((*publication.osr_depth_alignment)[0])||!std::isfinite((*publication.osr_depth_alignment)[1])))) {
        return 1;
    }
    const auto output = publication.output ? publication.output->GetDesc() : D3D12_RESOURCE_DESC{};
    const auto output_width = publication.output ? output.Width : vulkan_output->width;
    const auto output_height = publication.output ? output.Height : vulkan_output->height;
    const auto motion = publication.motion_vectors->GetDesc();
    std::uint32_t bits = 0;
    if ((publication.output && output.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) ||
        motion.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) bits |= 2;
    if (static_cast<std::uint64_t>(publication.output_x) + publication.output_width > output_width ||
        static_cast<std::uint64_t>(publication.output_y) + publication.output_height > output_height)
        bits |= 4;
    if (static_cast<std::uint64_t>(publication.motion_x) + publication.motion_width > motion.Width ||
        static_cast<std::uint64_t>(publication.motion_y) + publication.motion_height > motion.Height)
        bits |= 8;
    if (bits != 0 || publication.depth == nullptr) return bits;
    const auto depth = publication.depth->GetDesc();
    if (depth.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        publication.depth_width == 0 || publication.depth_height == 0) bits |= 16;
    if (static_cast<std::uint64_t>(publication.depth_x) + publication.depth_width > depth.Width ||
        static_cast<std::uint64_t>(publication.depth_y) + publication.depth_height > depth.Height)
        bits |= 32;
    if (!std::isfinite(publication.frame_time_delta_ms) ||
        publication.frame_time_delta_ms <= 0.0F) bits |= 64;
    if (!std::isfinite(publication.camera_near) || !std::isfinite(publication.camera_far))
        bits |= 128;
    return bits;
}

// 1187: the first eight refusals per reason, then at most one per second:
// result = the stream's low 32 bits, a = 1187, b = reason (1 tracking off,
// 2 invalid, 3 no colour token, 4 output snapshot, 5 vectors snapshot,
// 6 depth snapshot, 7 publication counter), c = invalid_bits for reason 2,
// or the snapshot HRESULT for reasons 4..6.
void record_refusal(const DlssMotionVectorPublication& publication,
    std::uint64_t reason, std::uint64_t detail = 0) noexcept {
    static std::array<std::atomic<unsigned>, 8> recorded{};
    static std::array<std::atomic_uint64_t, 8> deadlines{};
    if (reason >= recorded.size()) return;
    if(recorded[reason].fetch_add(1,std::memory_order_relaxed)>=8) {
        const auto now=GetTickCount64();auto before=deadlines[reason].load(std::memory_order_relaxed);
        if(now<before || !deadlines[reason].compare_exchange_strong(before,now+1000,std::memory_order_relaxed))return;
    }
    bridge_flight_logger().event(BridgeFlightOperation::luke_afw_stage,
        static_cast<std::int64_t>(publication.stream & 0xFFFFFFFFULL), 1187, reason, detail);
}

bool matching_description(
    const D3D12_RESOURCE_DESC& left,
    const D3D12_RESOURCE_DESC& right) noexcept {
    return left.Dimension == right.Dimension && left.Alignment == right.Alignment &&
        left.Width == right.Width && left.Height == right.Height &&
        left.DepthOrArraySize == right.DepthOrArraySize &&
        left.MipLevels == right.MipLevels && left.Format == right.Format &&
        left.SampleDesc.Count == right.SampleDesc.Count &&
        left.SampleDesc.Quality == right.SampleDesc.Quality &&
        left.Layout == right.Layout && left.Flags == right.Flags;
}

D3D12_RESOURCE_BARRIER transition_barrier(
    ID3D12Resource* resource,
    D3D12_RESOURCE_STATES before,
    D3D12_RESOURCE_STATES after) noexcept {
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = resource;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = before;
    barrier.Transition.StateAfter = after;
    return barrier;
}

struct DeferredResourceRelease {
    std::array<ComPtr<ID3D12Resource>, kSnapshotSlotCount * 3> items{};
    std::size_t count{};
    void push(ComPtr<ID3D12Resource>&& resource) noexcept {
        if (!resource) return;
        if (count < items.size()) {
            items[count++] = std::move(resource);
        } else {
            resource.Reset();
        }
    }
    void release_all() noexcept {
        for (std::size_t i = 0; i < count; ++i) items[i].Reset();
        count = 0;
    }
};

struct SnapshotPlan {
    bool enabled{};
    int ring_kind{}; // 0=output, 1=motion, 2=depth
    std::uint32_t failure_reason{};
    ID3D12Resource* source{};
    D3D12_RESOURCE_STATES source_state{D3D12_RESOURCE_STATE_COMMON};
    D3D12_RESOURCE_STATES snapshot_state{kSnapshotReadState};
    D3D12_RESOURCE_DESC description{};
    D3D12_RESOURCE_DESC source_description{};
    bool copy_mip0_only{};
    ComPtr<ID3D12Device> allocation_device;
    ComPtr<IUnknown> allocation_device_identity;
    bool need_retention{};
    std::size_t retained_capacity{kSnapshotSlotCount};
    std::size_t capacity{4};
    std::size_t selected{};
    bool slot_compatible{};
    bool reserved{};
    std::uint64_t recording_token{};
    D3D12_RESOURCE_STATES initial_state{D3D12_RESOURCE_STATE_COMMON};
    ComPtr<ID3D12Resource> resource;
    std::shared_ptr<const DlssSnapshotAllocation> allocation;
    std::shared_ptr<DlssSnapshotRetention> lifetime;
    bool recorded{};
};

HRESULT prepare_snapshot_plan(
    SnapshotPlan& plan,
    int ring_kind,
    std::uint32_t failure_reason,
    ID3D12Resource* source,
    D3D12_RESOURCE_STATES source_state,
    ID3D12GraphicsCommandList* producer_command_list,
    ID3D12CommandQueue* producer_queue,
    ID3D12Device* verified_producer_device,
    D3D12_RESOURCE_STATES snapshot_state,
    bool need_retention,
    std::size_t retained_capacity,
    bool dlss_float_motion) noexcept {
    if (source == nullptr || producer_command_list == nullptr || producer_queue == nullptr) {
        return E_POINTER;
    }
    ComPtr<ID3D12Device> source_device;
    ComPtr<ID3D12Device> command_device;
    ComPtr<ID3D12Device> queue_device;
    HRESULT result = source->GetDevice(IID_PPV_ARGS(source_device.GetAddressOf()));
    if (FAILED(result)) return result;
    result = producer_command_list->GetDevice(IID_PPV_ARGS(command_device.GetAddressOf()));
    if (FAILED(result)) return result;
    result = producer_queue->GetDevice(IID_PPV_ARGS(queue_device.GetAddressOf()));
    if (FAILED(result)) return result;
    ComPtr<ID3D12Device> allocation_device;
    if (verified_producer_device != nullptr) {
        // The in-process producer has already unwrapped and identity-checked
        // the devices returned by every resource/list/queue. Comparing the
        // reported wrapper identities here would recreate the Streamline false
        // mismatch this field exists to avoid.
        allocation_device = verified_producer_device;
    } else {
        if (!same_identity(source_device.Get(), command_device.Get()) ||
            !same_identity(source_device.Get(), queue_device.Get())) {
            return E_INVALIDARG;
        }
        allocation_device = source_device;
    }
    ComPtr<IUnknown> device_identity = identity(allocation_device.Get());
    if (!device_identity) return E_NOINTERFACE;

    D3D12_RESOURCE_DESC description = source->GetDesc();
    const D3D12_RESOURCE_DESC source_description = description;
    const D3D12_RESOURCE_FLAGS source_flags = description.Flags;
    const bool copy_mip0_only =
        description.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        description.DepthOrArraySize == 1 &&
        description.SampleDesc.Count == 1 &&
        description.MipLevels > 1 &&
        !(source_flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    if (copy_mip0_only) {
        description.MipLevels = 1;
    }
    // Snapshots are private committed default-heap read-only copies (SRV /
    // copy source). Reset source-specific placement alignment, layout (e.g.
    // tiled/reserved or row-major cross-adapter), and incompatible flags (such
    // as USE_TIGHT_ALIGNMENT, ALLOW_CROSS_ADAPTER, DENY_SHADER_RESOURCE,
    // ALLOW_SIMULTANEOUS_ACCESS, RT/UAV), preserving only ALLOW_DEPTH_STENCIL
    // for depth formats (or ALLOW_RENDER_TARGET for non-depth MSAA textures).
    description.Alignment = 0;
    description.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    description.Flags = (source_flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
        ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL
        : (description.SampleDesc.Count > 1
            ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
            : D3D12_RESOURCE_FLAG_NONE);
    // The observed NGX SR/RR MotionVectors input has the documented float-XY
    // contract. Dead Space allocates that field as RG16_TYPELESS. Preserve its
    // bits in the existing owned copy using the compatible RG16_FLOAT format;
    // never change the game resource or relax generic typeless SRV rejection.
    if (dlss_float_motion && description.Format == DXGI_FORMAT_R16G16_TYPELESS &&
        description.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D &&
        description.DepthOrArraySize == 1 && description.SampleDesc.Count == 1 &&
        !(source_flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) {
        description.Format = dlss_motion_snapshot_format(description.Format, true);
    }

    plan.enabled = true;
    plan.ring_kind = ring_kind;
    plan.failure_reason = failure_reason;
    plan.source = source;
    plan.source_state = source_state;
    plan.snapshot_state = snapshot_state;
    plan.description = description;
    plan.source_description = source_description;
    plan.copy_mip0_only = copy_mip0_only;
    plan.allocation_device = std::move(allocation_device);
    plan.allocation_device_identity = std::move(device_identity);
    plan.need_retention = need_retention;
    plan.retained_capacity = retained_capacity;
    return S_OK;
}

template <std::size_t SnapshotCount>
HRESULT select_snapshot_slot_locked(
    std::array<SnapshotSlot, SnapshotCount>& snapshots,
    std::size_t next_snapshot,
    SnapshotPlan& plan,
    std::uint64_t adaptive_publication,
    StreamState* adaptive_history,
    DeferredResourceRelease& deferred_release) noexcept {
    // Ordinary producers keep four slots; direct receipts and Luke use their
    // explicit bounds. Never overwrite a pending producer, CPU pin, active
    // unlocked recording, or GPU read. No producer wait/flush is introduced.
    const std::size_t capacity = plan.need_retention
        ? std::min(plan.retained_capacity, SnapshotCount) : 4;
    std::size_t selected = capacity;
    const auto reusable = [](const SnapshotSlot& slot) {
        return writer_complete(slot) &&
            (!slot.retention || (slot.retention.use_count() == 1 && slot.retention->reusable()));
    };
    const auto compatible = [&](const SnapshotSlot& slot) {
        return slot.resource && matching_description(slot.description, plan.description) &&
            slot.allocation_device_identity == plan.allocation_device_identity.Get();
    };
    if (adaptive_publication) {
        // Reuse matching backing before warming further slots. Pending copies,
        // resolved colors, and submitted readers still own their exact images.
        // Ordinary DLSS/Hybrid producers keep 3 steady slots (retaining slot 3
        // as an automatic burst overflow that retires after 120 calm frames);
        // Luke/RDR2 retention keeps its 4-slot steady baseline.
        const std::size_t steady_slots = adaptive_history != nullptr ? 4U : 3U;
        for (std::size_t index = 0; index < capacity; ++index) {
            auto& slot = snapshots[index];
            if (!reusable(slot)) continue;
            const bool is_compatible = compatible(slot);
            if ((index >= steady_slots || !is_compatible) && slot.resource && slot.last_adaptive_publication &&
                adaptive_publication - slot.last_adaptive_publication >= kGuideOverflowIdlePublications) {
                deferred_release.push(std::move(slot.resource));
                slot = {};
                continue;
            }
            if (selected == capacity && is_compatible) selected = index;
        }
    }
    if (selected == capacity && adaptive_history) {
        reclaim_luke_history_snapshot(*adaptive_history, [&](const DlssMotionVectorFrame& frame) {
            if (frame.epoch != adaptive_history->epoch || frame.serial > adaptive_history->serial ||
                adaptive_history->serial - frame.serial < kRdr2RecentGuideCount) return false;
            // Reclaim only if it exposes backing of the requested shape and
            // device. An incompatible texture wouldn't prevent an allocation.
            for (std::size_t index = 0; index < capacity; ++index) {
                const auto& slot = snapshots[index];
                if (slot.retention &&
                    (slot.retention == frame.motion_retention || slot.retention == frame.depth_retention) &&
                    compatible(slot)) {
                    selected = index;
                    return true;
                }
            }
            return false;
        });
    }
    for (std::size_t offset = 0; selected == capacity && offset < capacity; ++offset) {
        const auto index = (next_snapshot + offset) % capacity;
        if (reusable(snapshots[index])) selected = index;
    }
    if (selected == capacity) {
        return HRESULT_FROM_WIN32(ERROR_BUSY);
    }
    plan.capacity = capacity;
    plan.selected = selected;
    plan.slot_compatible = compatible(snapshots[selected]);
    return S_OK;
}

HRESULT record_snapshot_plan_unlocked(
    SnapshotPlan& plan,
    ID3D12GraphicsCommandList* producer_command_list) noexcept {
    if (!plan.slot_compatible) {
        D3D12_HEAP_PROPERTIES properties{};
        properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        properties.CreationNodeMask = 1;
        properties.VisibleNodeMask = 1;
        ComPtr<ID3D12Resource> resource;
        const HRESULT result = plan.allocation_device->CreateCommittedResource(
            &properties,
            D3D12_HEAP_FLAG_NONE,
            &plan.description,
            D3D12_RESOURCE_STATE_COMMON,
            nullptr,
            IID_PPV_ARGS(resource.GetAddressOf()));
        if (FAILED(result)) {
            if (bridge_flight_logger().enabled() || bridge_flight_logger().ram_enabled()) {
                static std::atomic<unsigned> failures{};
                if (failures.fetch_add(1, std::memory_order_relaxed) < 8) {
                    const auto& src = plan.source_description;
                    bridge_flight_logger().event(BridgeFlightOperation::luke_afw_stage,
                        static_cast<std::int64_t>(static_cast<std::uint32_t>(result)), 1365,
                        (static_cast<std::uint64_t>(src.Format) << 32) |
                            static_cast<std::uint32_t>(src.Flags),
                        (static_cast<std::uint64_t>(src.Layout) << 48) |
                            (static_cast<std::uint64_t>(src.MipLevels & 0xFFFFU) << 32) |
                            (src.Alignment & 0xFFFFFFFFULL));
                }
            }
            return result;
        }
        if (bridge_flight_logger().enabled() || bridge_flight_logger().ram_enabled()) {
            const auto bytes = plan.allocation_device->GetResourceAllocationInfo(0, 1, &plan.description).SizeInBytes;
            bridge_flight_logger().event(BridgeFlightOperation::luke_afw_stage, plan.description.Format, 1364,
                (std::uint64_t(plan.description.Width) << 32) | plan.description.Height, bytes);
        }
        std::shared_ptr<const DlssSnapshotAllocation> allocation;
        try {
            allocation = std::make_shared<const DlssSnapshotAllocation>(
                resource.Get(), plan.allocation_device.Get());
        } catch (...) {
            return E_OUTOFMEMORY;
        }
        plan.resource = std::move(resource);
        plan.allocation = std::move(allocation);
        plan.initial_state = D3D12_RESOURCE_STATE_COMMON;
    }

    // Mark recorded before touching producer_command_list so any partial
    // recording or unwind still quarantines the resource until Execute/Reset.
    plan.recorded = true;
    std::array<D3D12_RESOURCE_BARRIER, 2> before{};
    UINT before_count = 0;
    if (plan.source_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        before[before_count++] = transition_barrier(
            plan.source,
            plan.source_state,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
    }
    if (plan.initial_state != D3D12_RESOURCE_STATE_COPY_DEST) {
        before[before_count++] = transition_barrier(
            plan.resource.Get(), plan.initial_state, D3D12_RESOURCE_STATE_COPY_DEST);
    }
    if (before_count != 0) {
        producer_command_list->ResourceBarrier(before_count, before.data());
    }
    if (plan.copy_mip0_only) {
        D3D12_TEXTURE_COPY_LOCATION dst{};
        dst.pResource = plan.resource.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION src{};
        src.pResource = plan.source;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        producer_command_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    } else {
        producer_command_list->CopyResource(plan.resource.Get(), plan.source);
    }

    std::array<D3D12_RESOURCE_BARRIER, 2> after{};
    UINT after_count = 0;
    if (plan.source_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        after[after_count++] = transition_barrier(
            plan.source,
            D3D12_RESOURCE_STATE_COPY_SOURCE,
            plan.source_state);
    }
    after[after_count++] = transition_barrier(
        plan.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST, plan.snapshot_state);
    producer_command_list->ResourceBarrier(after_count, after.data());
    return S_OK;
}

SnapshotSlot* find_reserved_slot_locked(
    Registry& state,
    std::uint64_t stream_id,
    std::uint64_t token,
    int ring_kind,
    bool* in_retired = nullptr) noexcept {
    if (in_retired) *in_retired = false;
    if (token == 0) return nullptr;
    const auto scan = [&](StreamState& stream) -> SnapshotSlot* {
        auto& ring = ring_kind == 0 ? stream.output_snapshots
            : (ring_kind == 1 ? stream.snapshots : stream.depth_snapshots);
        for (auto& slot : ring) {
            if (slot.recording_token == token) return &slot;
        }
        return nullptr;
    };
    if (const auto it = state.streams.find(stream_id); it != state.streams.end()) {
        if (auto* slot = scan(it->second)) return slot;
    }
    for (auto& retired : state.retired_streams) {
        if (auto* slot = scan(retired)) {
            if (in_retired) *in_retired = true;
            return slot;
        }
    }
    return nullptr;
}

void quarantine_or_release_plans_locked(
    Registry& state,
    std::uint64_t stream_id,
    ID3D12GraphicsCommandList* producer_command_list,
    IUnknown* list_identity,
    std::array<SnapshotPlan, 3>& plans,
    DeferredResourceRelease& deferred_release) noexcept {
    bool any_recorded = false;
    for (auto& plan : plans) {
        if (!plan.reserved) continue;
        plan.reserved = false;
        SnapshotSlot* slot = find_reserved_slot_locked(
            state, stream_id, plan.recording_token, plan.ring_kind);
        if (!slot) continue;
        slot->recording_token = 0;
        if (plan.recorded && plan.resource) {
            any_recorded = true;
            slot->resource = std::move(plan.resource);
            slot->allocation_device = plan.allocation_device;
            slot->allocation_device_identity = plan.allocation_device_identity.Get();
            slot->allocation = std::move(plan.allocation);
            slot->description = plan.description;
            slot->state = plan.snapshot_state;
            slot->retention.reset();
            slot->producer_command_list = producer_command_list;
            slot->producer_identity = list_identity;
            slot->producer_fence.Reset();
            slot->producer_fence_value = 0;
            slot->producer_canceled = false;
            slot->writer_unknown = false;
            slot->submission_started = false;
            g_cancelable_snapshots.fetch_add(1, std::memory_order_release);
        } else if (!plan.slot_compatible) {
            deferred_release.push(std::move(plan.resource));
        }
    }
    if (any_recorded && (!state.retired_streams.empty() || !g_tracking_enabled.load(std::memory_order_acquire))) {
        g_retirement_pending.store(true, std::memory_order_release);
    }
}

struct Candidate {
    std::uint64_t first_publication{};
    std::shared_ptr<const DlssMotionVectorFrame> frame;
    std::shared_ptr<const DlssMotionVectorFrame> previous;
    std::shared_ptr<const DlssMotionVectorFrame> older;
};

// Diagnostic-only resolver receipts: at most 64 groups, once per second for
// each refusal. No frame/thread wait or admission policy is changed here.
// 1100 reason/token/sample; 1101 owner/epoch; 1102 retained token bounds;
// 1103 current/previous tokens + history count; 1104 epochs; 1105 serials;
// 1106 publications; 1107 unsubmitted lists; 1108 fence values; 1109 fences;
// 1110 canonical consumer device/queue; 1111 motion owners; 1112 depth owners;
// 1113 fence owners; 1114 producer queues; 1115 Wait HRESULT/failed publication.
void report_luke_token_refusal(unsigned reason,std::uint32_t token,
    const Registry& registry,const StreamState* owner,std::uint64_t stream_id,
    const DlssMotionVectorFrame* current,const DlssMotionVectorFrame* previous,
    ID3D12CommandQueue* queue,ID3D12Device* device,HRESULT wait=S_OK,
    std::uint64_t failed_publication=0) noexcept {
    try {
        auto& logger=bridge_flight_logger();
        if(!logger.enabled()&&!logger.ram_enabled())return;
        static std::atomic_uint reports{};
        static std::array<std::atomic_uint64_t,15> deadlines{};
        if(reason>=deadlines.size()||reports.load(std::memory_order_relaxed)>=64)return;
        const auto now=GetTickCount64();auto before=deadlines[reason].load(std::memory_order_relaxed);
        if(now<before||!deadlines[reason].compare_exchange_strong(before,now+1000,std::memory_order_relaxed))return;
        const auto sample=reports.fetch_add(1,std::memory_order_relaxed)+1;if(sample>64)return;
        std::uint32_t oldest{},newest{};
        const auto bounds=[&](const StreamState& candidate) {
            for(const auto& origin:candidate.luke_origin_history) {
                const auto value=origin->color_origin_token;
                oldest=oldest?std::min(oldest,value):value;newest=std::max(newest,value);
            }
        };
        if(owner)bounds(*owner);else for(const auto& [unused,candidate]:registry.streams)bounds(candidate);
        const auto address=[](IUnknown* object){return reinterpret_cast<std::uint64_t>(object);};
        const auto canonical=[&](IUnknown* object){return address(identity(object).Get());};
        const auto event=[&](unsigned stage,std::uint64_t a,std::uint64_t b) {
            logger.event(BridgeFlightOperation::luke_afw_stage,sample,stage,a,b);
        };
        logger.event(BridgeFlightOperation::luke_afw_stage,reason,1100,token,sample);
        event(1101,stream_id,owner?owner->epoch:0);event(1102,oldest,newest);
        event(1103,(std::uint64_t(current?current->color_origin_token:0)<<32)|
            (previous?previous->color_origin_token:0),owner?owner->luke_origin_history.size():0);
        event(1104,current?current->epoch:0,previous?previous->epoch:0);
        event(1105,current?current->serial:0,previous?previous->serial:0);
        event(1106,current?current->publication:0,previous?previous->publication:0);
        event(1107,current?address(current->producer_command_list.Get()):0,previous?address(previous->producer_command_list.Get()):0);
        event(1108,current?current->producer_fence_value:0,previous?previous->producer_fence_value:0);
        event(1109,current?address(current->producer_fence.Get()):0,previous?address(previous->producer_fence.Get()):0);
        event(1110,canonical(device),canonical(queue));
        event(1111,current?canonical(current->motion_snapshot_device.Get()):0,previous?canonical(previous->motion_snapshot_device.Get()):0);
        event(1112,current?canonical(current->depth_snapshot_device.Get()):0,previous?canonical(previous->depth_snapshot_device.Get()):0);
        event(1113,current?canonical(current->producer_fence_device.Get()):0,previous?canonical(previous->producer_fence_device.Get()):0);
        event(1114,current?canonical(current->producer_queue.Get()):0,previous?canonical(previous->producer_queue.Get()):0);
        logger.event(BridgeFlightOperation::luke_afw_stage,wait,1115,sample,failed_publication);
    }catch(...){}
}

// Bounded F9 receipts retain the actual admitted camera/guide contract without
// requiring another image capture. This observes values only; no GPU work,
// temporal policy or camera/motion conversion is performed here.
void report_luke_ingress_contract(const DlssMotionVectorFrame& frame) noexcept {
    try {
        auto& logger=bridge_flight_logger();
        if(!frame.color_origin_token||(!logger.enabled()&&!logger.ram_enabled()))return;
        static std::atomic_uint reports{};
        static std::atomic_uint64_t deadline{};
        const auto now=GetTickCount64();auto before=deadline.load(std::memory_order_relaxed);
        if(reports.load(std::memory_order_relaxed)>=64||now<before||
            !deadline.compare_exchange_strong(before,now+5000,std::memory_order_relaxed))return;
        const auto sample=reports.fetch_add(1,std::memory_order_relaxed)+1;
        if(sample>64)return;
        const auto pair=[](float a,float b) {
            return (std::uint64_t(std::bit_cast<std::uint32_t>(a))<<32)|std::bit_cast<std::uint32_t>(b);
        };
        const auto extent=[](std::uint32_t a,std::uint32_t b){return (std::uint64_t(a)<<32)|b;};
        const auto event=[&](unsigned stage,std::uint64_t a,std::uint64_t b) {
            logger.event(BridgeFlightOperation::luke_afw_stage,sample,stage,a,b);
        };
        event(1160,frame.stream,frame.native_production_sequence);
        event(1161,extent(frame.camera_frame_token,frame.color_origin_token),frame.publication);
        event(1162,extent(frame.output_width,frame.output_height),extent(frame.motion_width,frame.motion_height));
        event(1163,extent(frame.depth_width,frame.depth_height),pair(frame.scale_x,frame.scale_y));
        event(1164,pair(frame.jitter_x,frame.jitter_y),pair(frame.frame_time_delta_ms,frame.camera_fov_vertical));
        event(1165,pair(frame.camera_near,frame.camera_far),std::uint64_t(frame.reset)|
            (std::uint64_t(frame.jittered)<<1)|(std::uint64_t(frame.depth_inverted)<<2)|
            (std::uint64_t(frame.depth_infinite)<<3)|(std::uint64_t(frame.camera_data_valid)<<4)|
            (std::uint64_t(frame.camera_matrices_valid)<<5)|
            (std::uint64_t(static_cast<std::uint32_t>(frame.raw_camera_motion_included))<<8));
        event(1166,pair(frame.camera_position[0],frame.camera_position[1]),pair(frame.camera_position[2],frame.calibrated_game_eye_baseline));
        event(1167,pair(frame.camera_right[0],frame.camera_right[1]),pair(frame.camera_right[2],frame.camera_up[0]));
        event(1168,pair(frame.camera_up[1],frame.camera_up[2]),pair(frame.camera_forward[0],frame.camera_forward[1]));
        event(1169,pair(frame.camera_forward[2],0),extent(frame.source_motion_x,frame.source_depth_x));
        for(unsigned i=0;i<4;++i) {
            const auto base=i*4;
            event(1170+i,pair(frame.camera_view_to_clip[base],frame.camera_view_to_clip[base+1]),
                pair(frame.camera_view_to_clip[base+2],frame.camera_view_to_clip[base+3]));
            event(1174+i,pair(frame.raw_clip_to_previous_clip[base],frame.raw_clip_to_previous_clip[base+1]),
                pair(frame.raw_clip_to_previous_clip[base+2],frame.raw_clip_to_previous_clip[base+3]));
        }
    }catch(...){}
}

// Where an eye's DLSS inputs sit in their render targets. Both eyes often
// share one double-wide target with the left eye on the left - UEVR's depth,
// for one - so the eye further left is eye 0 whichever evaluates first.
[[nodiscard]] std::pair<std::uint32_t, std::uint32_t> input_offset(
    const DlssMotionVectorFrame& frame) noexcept {
    return {frame.depth ? frame.source_depth_x : 0U, frame.source_motion_x};
}

}  // namespace

std::shared_ptr<const DlssMotionVectorFrame> publish_dlss_motion_vectors(
    const DlssMotionVectorPublication& publication) noexcept {
    try {
        if (!g_tracking_enabled.load(std::memory_order_acquire)) {
            record_refusal(publication, 1);
            return {};
        }

        // Perform all D3D12 COM inspection outside registry().mutex so third-party
        // D3D12 hooks (e.g. game VR plugins hooking command-list + ExecuteCommandLists
        // under a shared mutex) cannot AB-BA deadlock with our ExecuteCommandLists hook.
        if (const auto bits = invalid_bits(publication); bits != 0) {
            auto& state = registry();
            std::scoped_lock lock(state.mutex);
            if (!g_tracking_enabled.load(std::memory_order_acquire)) {
                record_refusal(publication, 1);
                return {};
            }
            ++state.statistics.invalid_publications;
            state.statistics.status = DlssMotionVectorStatus::invalid_input;
            record_refusal(publication, 2, bits);
            return {};
        }

        const auto list_identity = identity(publication.producer_command_list);
        const bool retain_snapshots =
            publication.protect_snapshot_lifetime || publication.direct_output_receipt;
        const std::size_t retained_capacity =
            publication.direct_output_receipt ? 6 : kSnapshotSlotCount;

        std::array<SnapshotPlan, 3> plans{};
        HRESULT prep_hr = list_identity ? S_OK : E_NOINTERFACE;
        std::uint32_t prep_reason = publication.snapshot_output ? 4U : 5U;
        if (SUCCEEDED(prep_hr) && publication.snapshot_output) {
            prep_reason = 4;
            prep_hr = prepare_snapshot_plan(
                plans[0], 0, 4, publication.output, publication.output_resource_state,
                publication.producer_command_list, publication.producer_queue,
                publication.verified_producer_device, D3D12_RESOURCE_STATE_COMMON,
                false, kSnapshotSlotCount, false);
        }
        if (SUCCEEDED(prep_hr)) {
            prep_reason = 5;
            prep_hr = prepare_snapshot_plan(
                plans[1], 1, 5, publication.motion_vectors, publication.resource_state,
                publication.producer_command_list, publication.producer_queue,
                publication.verified_producer_device, kSnapshotReadState,
                retain_snapshots, retained_capacity, publication.dlss_float_motion);
        }
        const bool capture_depth = publication.depth != nullptr &&
            g_depth_capture_enabled.load(std::memory_order_acquire);
        if (SUCCEEDED(prep_hr) && capture_depth) {
            prep_reason = 6;
            prep_hr = prepare_snapshot_plan(
                plans[2], 2, 6, publication.depth, publication.depth_resource_state,
                publication.producer_command_list, publication.producer_queue,
                publication.verified_producer_device, kSnapshotReadState,
                retain_snapshots, retained_capacity, false);
        }
        if (FAILED(prep_hr)) {
            auto& state = registry();
            std::scoped_lock lock(state.mutex);
            if (!g_tracking_enabled.load(std::memory_order_acquire)) {
                record_refusal(publication, 1);
                return {};
            }
            ++state.statistics.snapshot_failures;
            state.statistics.status = DlssMotionVectorStatus::invalid_input;
            record_refusal(publication, prep_reason, static_cast<std::uint32_t>(prep_hr));
            return {};
        }

        // Pre-allocate frame and retention control blocks outside the lock so
        // OOM fails cleanly before any command-list copy is recorded.
        auto frame = std::make_shared<DlssMotionVectorFrame>();
        for (auto& plan : plans) {
            if (plan.enabled && plan.need_retention) {
                plan.lifetime = std::make_shared<DlssSnapshotRetention>();
            }
        }

        long motion_dx = 0, motion_dy = 0, depth_dx = 0, depth_dy = 0;
        if (!publication.protect_snapshot_lifetime) {
            const auto& motion = plans[1].source_description;
            motion_dx = dlss_input_offset_within_region(publication.motion_x,
                publication.output_x, publication.motion_width, publication.output_width, motion.Width);
            motion_dy = dlss_input_offset_within_region(publication.motion_y,
                publication.output_y, publication.motion_height, publication.output_height, motion.Height);
            if (capture_depth) {
                const auto& depth = plans[2].source_description;
                depth_dx = dlss_input_offset_within_region(publication.depth_x,
                    publication.output_x, publication.depth_width, publication.output_width, depth.Width);
                depth_dy = dlss_input_offset_within_region(publication.depth_y,
                    publication.output_y, publication.depth_height, publication.output_height, depth.Height);
            }
            static std::atomic<unsigned> realigned_records{0};
            if ((motion_dx | motion_dy | depth_dx | depth_dy) != 0 &&
                realigned_records.fetch_add(1, std::memory_order_relaxed) < 16) {
                // 1186: a = vectors' removed x << 32 | y, b = depth's (signed
                // 32-bit texels), result = the stream's low 32 bits.
                const auto pair = [](long x, long y) {
                    return (std::uint64_t(std::uint32_t(x)) << 32) | std::uint32_t(y);
                };
                bridge_flight_logger().event(BridgeFlightOperation::luke_afw_stage,
                    static_cast<std::int64_t>(publication.stream & 0xFFFFFFFFULL), 1186,
                    pair(motion_dx, motion_dy), pair(depth_dx, depth_dy));
            }
        }

        auto& state = registry();
        DeferredResourceRelease deferred_release{};
        struct ReservationGuard {
            Registry& state;
            std::uint64_t stream_id;
            ID3D12GraphicsCommandList* list;
            IUnknown* list_id;
            std::array<SnapshotPlan, 3>& plans;
            DeferredResourceRelease& deferred_release;
            bool active{};
            ~ReservationGuard() {
                if (!active) return;
                try {
                    std::scoped_lock lock(state.mutex);
                    quarantine_or_release_plans_locked(
                        state, stream_id, list, list_id, plans, deferred_release);
                } catch (...) {}
                deferred_release.release_all();
            }
        } reservation_guard{
            state, publication.stream, publication.producer_command_list,
            list_identity.Get(), plans, deferred_release, false
        };

        // Phase 1 (locked, zero D3D12 calls): select and reserve slots.
        {
            std::scoped_lock lock(state.mutex);
            if (!g_tracking_enabled.load(std::memory_order_acquire)) {
                record_refusal(publication, 1);
                return {};
            }
            auto& stream = state.streams[publication.stream];
            const std::uint64_t adaptive_publication = state.next_publication;
            auto* adaptive_history =
                retain_snapshots && publication.protect_snapshot_lifetime ? &stream : nullptr;

            const auto select_for_plan = [&](SnapshotPlan& plan) -> HRESULT {
                if (!plan.enabled) return S_OK;
                auto& ring = plan.ring_kind == 0 ? stream.output_snapshots
                    : (plan.ring_kind == 1 ? stream.snapshots : stream.depth_snapshots);
                const std::size_t next_index = plan.ring_kind == 0 ? stream.next_output_snapshot
                    : (plan.ring_kind == 1 ? stream.next_snapshot : stream.next_depth_snapshot);
                const auto try_select = [&] {
                    return select_snapshot_slot_locked(
                        ring, next_index, plan,
                        plan.ring_kind == 0 ? 0ULL : adaptive_publication,
                        plan.ring_kind == 0 ? nullptr : adaptive_history,
                        deferred_release);
                };
                HRESULT hr = try_select();
                while (hr == HRESULT_FROM_WIN32(ERROR_BUSY) &&
                    plan.ring_kind != 0 && publication.protect_snapshot_lifetime &&
                    reclaim_luke_history_snapshot(stream)) {
                    hr = try_select();
                }
                return hr;
            };

            for (auto& plan : plans) {
                const HRESULT hr = select_for_plan(plan);
                if (FAILED(hr)) {
                    ++state.statistics.snapshot_failures;
                    state.statistics.status = DlssMotionVectorStatus::invalid_input;
                    record_refusal(publication, plan.failure_reason, static_cast<std::uint32_t>(hr));
                    return {};
                }
            }

            // All required slots selected: pin each slot with a unique recording_token
            // so concurrent publishers or retirement cannot touch them while unlocked.
            for (auto& plan : plans) {
                if (!plan.enabled) continue;
                auto& ring = plan.ring_kind == 0 ? stream.output_snapshots
                    : (plan.ring_kind == 1 ? stream.snapshots : stream.depth_snapshots);
                auto& slot = ring[plan.selected];
                std::uint64_t token = state.next_recording_token++;
                if (token == 0) token = state.next_recording_token++;
                plan.recording_token = token;
                slot.recording_token = token;
                plan.reserved = true;
                if (plan.slot_compatible) {
                    plan.resource = slot.resource;
                    plan.allocation = slot.allocation;
                    plan.initial_state = slot.state;
                } else {
                    deferred_release.push(std::move(slot.resource));
                    slot.allocation_device.Reset();
                    slot.allocation_device_identity = nullptr;
                    slot.allocation.reset();
                    slot.description = {};
                    slot.state = D3D12_RESOURCE_STATE_COMMON;
                    slot.retention.reset();
                    slot.producer_command_list.Reset();
                    slot.producer_identity = nullptr;
                    slot.producer_fence.Reset();
                    slot.producer_fence_value = 0;
                    slot.producer_canceled = false;
                    slot.writer_unknown = false;
                    slot.submission_started = false;
                }
            }
            reservation_guard.active = true;
        }
        deferred_release.release_all();

        // Phase 2 (unlocked): perform all D3D12 resource creation and copy recording.
        HRESULT record_hr = S_OK;
        std::uint32_t record_failure_reason = 5;
        for (auto& plan : plans) {
            if (!plan.enabled) continue;
            const HRESULT hr = record_snapshot_plan_unlocked(plan, publication.producer_command_list);
            if (FAILED(hr)) {
                record_hr = hr;
                record_failure_reason = plan.failure_reason;
                break;
            }
        }

        // Phase 3 (locked, zero D3D12 calls): commit publication or quarantine recorded copies.
        {
            std::scoped_lock lock(state.mutex);
            const bool tracking_active = g_tracking_enabled.load(std::memory_order_acquire);
            bool any_in_retired = false;
            std::array<SnapshotSlot*, 3> resolved_slots{};
            if (SUCCEEDED(record_hr) && tracking_active) {
                for (std::size_t i = 0; i < plans.size(); ++i) {
                    if (!plans[i].enabled) continue;
                    bool in_retired = false;
                    resolved_slots[i] = find_reserved_slot_locked(
                        state, publication.stream, plans[i].recording_token,
                        plans[i].ring_kind, &in_retired);
                    if (!resolved_slots[i] || in_retired) {
                        any_in_retired = true;
                    }
                }
            }

            if (FAILED(record_hr) || !tracking_active || any_in_retired ||
                state.next_publication == 0) {
                quarantine_or_release_plans_locked(
                    state, publication.stream, publication.producer_command_list,
                    list_identity.Get(), plans, deferred_release);
                reservation_guard.active = false;
                if (!tracking_active) {
                    record_refusal(publication, 1);
                } else if (FAILED(record_hr)) {
                    ++state.statistics.snapshot_failures;
                    state.statistics.status = DlssMotionVectorStatus::invalid_input;
                    record_refusal(publication, record_failure_reason, static_cast<std::uint32_t>(record_hr));
                } else if (state.next_publication == 0) {
                    ++state.statistics.invalid_publications;
                    state.statistics.status = DlssMotionVectorStatus::invalid_input;
                    record_refusal(publication, 7);
                } else {
                    record_refusal(publication, 1);
                }
                return {};
            }

            const std::uint32_t color_origin_token = publication.protect_snapshot_lifetime
                ? state.color_origin_tokens.allocate() : 0;
            if (publication.protect_snapshot_lifetime && !color_origin_token) {
                quarantine_or_release_plans_locked(
                    state, publication.stream, publication.producer_command_list,
                    list_identity.Get(), plans, deferred_release);
                reservation_guard.active = false;
                ++state.statistics.invalid_publications;
                state.statistics.status = DlssMotionVectorStatus::invalid_input;
                record_refusal(publication, 3);
                return {};
            }

            auto& stream = state.streams[publication.stream];
            const auto& last = stream.latest;
            const bool resized = last && (last->output_width != publication.output_width ||
                last->output_height != publication.output_height ||
                last->motion_width != publication.motion_width || last->motion_height != publication.motion_height ||
                last->depth_width != publication.depth_width || last->depth_height != publication.depth_height);
            const bool reset = publication.reset || resized;
            if (reset) {
                ++stream.epoch;
                stream.serial = 0;
                stream.previous.reset();
                stream.previous2.reset();
                stream.latest.reset();
                // These immutable records can still be named by a color already
                // in flight. The same bounded ring/reader ownership prevents reuse.
                if (!stream.retain_reset_origins) stream.luke_origin_history.clear();
            }

            const std::uint64_t committed_publication = state.next_publication++;
            const std::uint64_t adaptive_publication = committed_publication;
            for (std::size_t i = 0; i < plans.size(); ++i) {
                auto& plan = plans[i];
                if (!plan.enabled) continue;
                auto& slot = *resolved_slots[i];
                slot.recording_token = 0;
                slot.resource = plan.resource;
                slot.allocation_device = plan.allocation_device;
                slot.allocation_device_identity = plan.allocation_device_identity.Get();
                slot.allocation = plan.allocation;
                slot.description = plan.description;
                slot.state = plan.snapshot_state;
                slot.retention = plan.lifetime;
                slot.producer_command_list = publication.producer_command_list;
                slot.producer_identity = list_identity.Get();
                slot.producer_fence.Reset();
                slot.producer_fence_value = 0;
                slot.last_adaptive_publication = plan.ring_kind == 0 ? 0ULL : adaptive_publication;
                slot.producer_canceled = false;
                slot.writer_unknown = false;
                slot.submission_started = false;
                plan.reserved = false;
                g_cancelable_snapshots.fetch_add(1, std::memory_order_release);
                auto& next_index = plan.ring_kind == 0 ? stream.next_output_snapshot
                    : (plan.ring_kind == 1 ? stream.next_snapshot : stream.next_depth_snapshot);
                next_index = (plan.selected + 1) % plan.capacity;
                ++state.statistics.snapshot_copies;
            }
            if (plans[2].enabled) {
                ++state.statistics.depth_publications;
            }
            reservation_guard.active = false;

            frame->stream = publication.stream;
            frame->epoch = stream.epoch;
            frame->previous_serial = stream.serial;
            frame->serial = ++stream.serial;
            frame->publication = committed_publication;
            frame->color_origin_token = color_origin_token;
            ++state.statistics.published;
            frame->output = publication.snapshot_output
                ? std::move(plans[0].resource)
                : publication.output;
            frame->motion_vectors = std::move(plans[1].resource);
            frame->motion_snapshot_device = std::move(plans[1].allocation_device);
            frame->depth_snapshot_device = std::move(plans[2].allocation_device);
            frame->motion_allocation = std::move(plans[1].allocation);
            frame->depth_allocation = std::move(plans[2].allocation);
            frame->producer_queue = publication.producer_queue;
            frame->verified_producer_device =
                publication.verified_producer_device;
            frame->output_x = publication.output_x;
            frame->output_y = publication.output_y;
            frame->output_width = publication.output_width;
            frame->output_height = publication.output_height;
            frame->output_slice = 0;
            frame->motion_x = static_cast<std::uint32_t>(publication.motion_x - motion_dx);
            frame->motion_y = static_cast<std::uint32_t>(publication.motion_y - motion_dy);
            frame->source_motion_x = publication.motion_x;
            frame->motion_width = publication.motion_width;
            frame->motion_height = publication.motion_height;
            frame->motion_slice = 0;
            frame->scale_x = publication.scale_x == 0.0F ? 1.0F : publication.scale_x;
            frame->scale_y = publication.scale_y == 0.0F ? 1.0F : publication.scale_y;
            frame->jitter_x = publication.jitter_x;
            frame->jitter_y = publication.jitter_y;
            frame->previous_jitter_x = stream.jitter_x;
            frame->previous_jitter_y = stream.jitter_y;
            frame->resource_state = kSnapshotReadState;
            frame->jittered = publication.jittered;
            frame->reset = reset;
            frame->depth = std::move(plans[2].resource);
            frame->motion_retention = std::move(plans[1].lifetime);
            frame->depth_retention = std::move(plans[2].lifetime);
            frame->camera_frame_token = publication.camera_frame_token;
            frame->camera_frame_token_valid = publication.camera_frame_token_valid;
            frame->native_production_sequence = publication.native_production_sequence;
            frame->source_clock_owner=publication.source_clock_owner;frame->source_clock_sequence=publication.source_clock_sequence;
            frame->eye_render=publication.eye_render;
            frame->raw_motion_native_span = publication.raw_motion_native_span;
            frame->raw_motion_native_span_confirmed = publication.raw_motion_native_span_confirmed;
            frame->raw_motion_variable_interval = publication.raw_motion_variable_interval;
            frame->motion_interval_native_view_rows = publication.motion_interval_native_view_rows;
            frame->compose_native_object_history = publication.compose_native_object_history;
            frame->osr_native_cabin_motion = publication.osr_native_cabin_motion;
            frame->osr_depth_alignment = publication.osr_depth_alignment;
            frame->raw_motion_color_aligned = publication.raw_motion_color_aligned;
            frame->source_camera_time = publication.source_camera_time;
            frame->gta_headlock=publication.gta_headlock;
            frame->camera_pending = publication.camera_pending && !publication.camera_data_valid;
            frame->depth_x = static_cast<std::uint32_t>(publication.depth_x - depth_dx);
            frame->depth_y = static_cast<std::uint32_t>(publication.depth_y - depth_dy);
            frame->source_depth_x = publication.depth_x;
            frame->depth_width = publication.depth_width;
            frame->depth_height = publication.depth_height;
            frame->depth_resource_state = kSnapshotReadState;
            frame->frame_time_delta_ms = publication.frame_time_delta_ms;
            frame->camera_near = publication.camera_near;
            frame->camera_far = publication.camera_far;
            frame->depth_inverted = publication.depth_inverted;
            frame->depth_infinite = publication.depth_infinite;
            frame->camera_position = publication.camera_position;
            frame->camera_up = publication.camera_up;
            frame->camera_right = publication.camera_right;
            frame->camera_forward = publication.camera_forward;
            frame->camera_fov_vertical = publication.camera_fov_vertical;
            frame->camera_data_valid = publication.camera_data_valid;
            frame->camera_view_to_clip = publication.camera_view_to_clip;
            frame->camera_clip_to_view = publication.camera_clip_to_view;
            frame->camera_matrices_valid = publication.camera_matrices_valid;
            frame->raw_camera_motion_included = publication.raw_camera_motion_included;
            frame->raw_clip_to_previous_clip = publication.raw_clip_to_previous_clip;
            frame->raw_previous_clip_to_clip = publication.raw_previous_clip_to_clip;
            frame->producer_command_list = publication.producer_command_list;
            const bool may_interleave = publication.protect_snapshot_lifetime &&
                (!frame->native_production_sequence||frame->source_clock_owner) && frame->publication >= 3 && stream.latest &&
                stream.latest->publication + 1 != frame->publication;
            const auto interleaved_middle = may_interleave
                ? protected_publication(state, frame->publication - 1) : nullptr;
            const auto interleaved_older = may_interleave
                ? protected_publication(state, frame->publication - 2) : nullptr;
            const bool interleaved = interleaved_frames(*frame, interleaved_middle, interleaved_older);
            if (publication.protect_snapshot_lifetime && !frame->camera_pending) {
                // Calibrate exactly once in immutable production order. Consumer
                // queries may lag, repeat or skip; none may select newer cameras
                // to calibrate an older color-carried identity.
                const auto camera_sample = [](const auto& value) {
                    return LukeUnitCamera{value->camera_position, value->camera_right,
                        value->frame_time_delta_ms, value->camera_data_valid && !value->reset};
                };
                const auto& older = interleaved ? interleaved_older : stream.previous;
                const auto& middle = interleaved ? interleaved_middle : stream.latest;
                const bool consecutive = interleaved || (older && middle &&
                    older->stream == frame->stream && middle->stream == frame->stream &&
                    older->epoch == frame->epoch && middle->epoch == frame->epoch &&
                    older->serial + 1 == middle->serial && middle->serial + 1 == frame->serial &&
                    older->publication + 1 == middle->publication &&
                    middle->publication + 1 == frame->publication &&
                    older->color_origin_token != 0 &&
                    std::uint64_t(older->color_origin_token) + 1 == middle->color_origin_token &&
                    std::uint64_t(middle->color_origin_token) + 1 == frame->color_origin_token);
                const float sample = consecutive
                    ? luke_camera_separation(camera_sample(older), camera_sample(middle), camera_sample(frame)) : 0;
                frame->calibrated_game_eye_baseline = stream.retain_reset_origins
                    ? stream.scene_camera_units.observe(frame->epoch,frame->publication,sample)
                    : stream.camera_units.observe(frame->epoch,frame->publication,sample);
            }
            if (stream.previous && stream.previous->epoch == frame->epoch &&
                stream.previous->serial + 2 == frame->serial &&
                stream.previous->publication + 2 == frame->publication) {
                // Exact N-2 scalar camera survives eviction of that GPU snapshot.
                frame->previous_same_native_camera=dlss_native_camera_history(*stream.previous);
            }
            if (interleaved)
                frame->previous_same_native_camera = dlss_native_camera_history(*interleaved_older);
            report_luke_ingress_contract(*frame);
            if (two_frame_capture_active()) {
                TwoFrameGuideContract contract{};
                contract.stage = "ngx_ingress";
                contract.native_camera_token = frame->camera_frame_token;
                contract.color_origin_token = frame->color_origin_token;
                contract.native_production_sequence = frame->native_production_sequence;
                contract.stream = frame->stream;
                contract.publication = frame->publication;
                contract.serial = frame->serial;
                contract.previous_serial = frame->previous_serial;
                contract.motion_width = frame->motion_width;
                contract.motion_height = frame->motion_height;
                contract.depth_width = frame->depth_width;
                contract.depth_height = frame->depth_height;
                contract.output_width = frame->output_width;
                contract.output_height = frame->output_height;
                contract.scale_x = frame->scale_x;
                contract.scale_y = frame->scale_y;
                contract.jitter_x = frame->jitter_x;
                contract.jitter_y = frame->jitter_y;
                contract.frame_time_delta_ms = frame->frame_time_delta_ms;
                contract.camera_near = frame->camera_near;
                contract.camera_far = frame->camera_far;
                contract.reset = frame->reset;
                contract.jittered = frame->jittered;
                contract.depth_inverted = frame->depth_inverted;
                contract.depth_infinite = frame->depth_infinite;
                contract.camera_position = frame->camera_position;
                contract.camera_right = frame->camera_right;
                contract.camera_up = frame->camera_up;
                contract.camera_forward = frame->camera_forward;
                contract.camera_fov_vertical = frame->camera_fov_vertical;
                contract.view_to_clip = frame->camera_view_to_clip;
                contract.raw_camera_motion_included = frame->raw_camera_motion_included;
                contract.raw_motion_native_span = frame->raw_motion_native_span;
                contract.raw_clip_to_previous_clip = frame->raw_clip_to_previous_clip;
                contract.raw_previous_clip_to_clip = frame->raw_previous_clip_to_clip;
                contract.clip_to_view = frame->camera_clip_to_view;
                two_frame_capture_guide_contract(contract);
            }
            stream.jitter_x = publication.jitter_x;
            stream.jitter_y = publication.jitter_y;
            if (stream.first_publication == 0) {
                stream.first_publication = frame->publication;
            }
            stream.previous2 = std::move(stream.previous);
            stream.previous = std::move(stream.latest);
            stream.latest = std::move(frame);
            if (publication.protect_snapshot_lifetime) {
                stream.luke_origin_history.push_back(stream.latest);
                while (stream.luke_origin_history.size() > kLukeOriginHistoryCount)
                    stream.luke_origin_history.pop_front();
            } else {
                stream.luke_origin_history.clear();
            }
            if (state.statistics.used == 0) {
                state.statistics.status = DlssMotionVectorStatus::output_not_direct;
            }
            return stream.latest;
        }
    } catch (...) {
        report_dlss_motion_vector_status(DlssMotionVectorStatus::invalid_input);
        return {};
    }
}

void configure_dlss_depth_capture(bool enabled) noexcept {
    g_depth_capture_enabled.store(enabled, std::memory_order_release);
}

void configure_dlss_motion_vector_tracking(bool enabled) noexcept {
    const bool previous = g_tracking_enabled.exchange(enabled, std::memory_order_acq_rel);
    if (enabled == previous) return;
    try {
        auto& state = registry();
        std::scoped_lock lock(state.mutex);
        if (!enabled) {
            // The layer's drained consumer boundary requests retirement. The
            // per-slot writer receipt will still protect copies recorded on an
            // application list that has not actually executed yet.
            state.eye_orders.clear();
            g_retirement_pending.store(!state.streams.empty() || !state.retired_streams.empty(),
                std::memory_order_release);
            state.statistics.status = DlssMotionVectorStatus::disabled;
            return;
        }
        // Re-enabling without a layer-side retirement must not expose stale
        // vectors. Preserve the slot resources (and therefore any in-flight GPU
        // lifetime), but start fresh stream epochs and temporal ownership.
        for (auto& [unused_stream_id, stream] : state.streams) {
            static_cast<void>(unused_stream_id);
            ++stream.epoch;
            stream.serial = 0;
            stream.first_publication = 0;
            stream.jitter_x = 0.0F;
            stream.jitter_y = 0.0F;
            stream.previous.reset();
            stream.previous2.reset();
            stream.latest.reset();
            stream.luke_origin_history.clear();
        }
        state.eye_orders.clear();
        state.statistics = {};
        state.statistics.status = DlssMotionVectorStatus::waiting_for_dlss;
        collect_retired(state);
    } catch (...) {
    }
}

void retire_disabled_dlss_motion_vector_resources() noexcept {
    if(!g_retirement_pending.load(std::memory_order_acquire))return;
    try {
        auto& state = registry();
        std::scoped_lock lock(state.mutex);
        if (!g_tracking_enabled.load(std::memory_order_acquire)) {
            state.retired_streams.reserve(state.retired_streams.size()+state.streams.size());
            for(auto& [unused,stream]:state.streams)state.retired_streams.push_back(std::move(stream));
            state.streams.clear();
            state.eye_orders.clear();
            state.statistics = {};
            state.statistics.status = DlssMotionVectorStatus::disabled;
        }
        collect_retired(state);
    } catch (...) {
    }
}

void retire_dlss_motion_vector_stream(std::uint64_t stream) noexcept {
    try {
        auto& state = registry();
        std::scoped_lock lock(state.mutex);
        state.retired_streams.reserve(state.retired_streams.size()+1);
        auto retired = state.streams.extract(stream);
        if (!retired.empty()) {
            state.retired_streams.push_back(std::move(retired.mapped()));
            g_retirement_pending.store(true,std::memory_order_release);
            collect_retired(state);
        }
        // A pair with this stream in it is a pair no more.
        std::erase_if(state.eye_orders, [&](const auto& entry) {
            return entry.first.first == stream || entry.first.second == stream;
        });
    } catch (...) {
    }
}

void invalidate_dlss_motion_vector_stream_history(std::uint64_t stream_id) noexcept {
    try {
        auto& state = registry();
        std::scoped_lock lock(state.mutex);
        const auto found = state.streams.find(stream_id);
        if (found == state.streams.end()) return;
        auto& stream = found->second;
        ++stream.epoch;
        stream.serial = 0;
        stream.first_publication = 0;
        stream.jitter_x = stream.jitter_y = 0;
        stream.previous.reset();
        stream.previous2.reset();
        stream.latest.reset();
        stream.luke_origin_history.clear();
        state.statistics.status = DlssMotionVectorStatus::temporal_mismatch;
    } catch (...) {
    }
}

bool attach_dlss_motion_vector_camera(std::uint64_t stream_id, std::uint64_t publication,
    const DlssCameraAttachment& camera) noexcept {
    try {
        auto& state = registry();
        std::scoped_lock lock(state.mutex);
        const auto it = state.streams.find(stream_id);
        if (it == state.streams.end()) return false;
        auto& stream = it->second;
        std::shared_ptr<const DlssMotionVectorFrame> found;
        for (const auto& candidate : {stream.latest, stream.previous, stream.previous2})
            if (candidate && candidate->publication == publication) { found = candidate; break; }
        if (!found) for (const auto& candidate : stream.luke_origin_history)
            if (candidate->publication == publication) { found = candidate; break; }
        if (!found || !found->camera_pending || found->camera_data_valid) return false;
        for (const auto* values : {&camera.view_to_clip, &camera.clip_to_view})
            for (float v : *values) if (!std::isfinite(v)) return false;
        for (const auto* values : {&camera.position, &camera.right, &camera.up, &camera.forward})
            for (float v : *values) if (!std::isfinite(v)) return false;
        // The frames were made here and handed out as const; this one is still
        // incomplete by its own contract (camera_pending).
        auto& frame = const_cast<DlssMotionVectorFrame&>(*found);
        frame.camera_position = camera.position;
        frame.camera_right = camera.right;
        frame.camera_up = camera.up;
        frame.camera_forward = camera.forward;
        frame.camera_view_to_clip = camera.view_to_clip;
        frame.camera_clip_to_view = camera.clip_to_view;
        frame.camera_near = camera.near_z;
        frame.camera_far = camera.far_z;
        frame.camera_fov_vertical = camera.fov_vertical;
        frame.camera_data_valid = frame.camera_matrices_valid = true;
        // The camera belongs to this exact frame: its publication is its token,
        // consecutive like a producer's frame index, as interleaved history
        // and AFW's native-motion contract require.
        frame.camera_frame_token = static_cast<decltype(frame.camera_frame_token)>(frame.publication);
        frame.camera_frame_token_valid = true;
        frame.camera_world = camera.world;
        frame.camera_pending = false;
        // A later frame has already taken its N-2 scalar camera from this one
        // without it; that copy stays invalid, so that frame will not join.
        const bool late = stream.latest && stream.latest.get() != found.get();
        if (!late) {
            // As publish decides for a camera that arrives with its frame: under
            // alternate-eye rendering the other eye's frame lies between this
            // one and its same-eye predecessor, and calibration spans the three.
            const bool may_interleave = (!frame.native_production_sequence||frame.source_clock_owner) && frame.publication >= 3 &&
                stream.previous && stream.previous->publication + 1 != frame.publication;
            const auto interleaved_middle = may_interleave ? protected_publication(state, frame.publication - 1) : nullptr;
            const auto interleaved_older = may_interleave ? protected_publication(state, frame.publication - 2) : nullptr;
            const bool interleaved = interleaved_frames(frame, interleaved_middle, interleaved_older);
            const auto middle = interleaved ? interleaved_middle : stream.previous;
            const auto older = interleaved ? interleaved_older : stream.previous2;
            const auto camera_sample = [](const auto& value) {
                return LukeUnitCamera{value->camera_position, value->camera_right,
                    value->frame_time_delta_ms, value->camera_data_valid && !value->reset};
            };
            const bool consecutive = interleaved || (older && middle &&
                older->stream == frame.stream && middle->stream == frame.stream &&
                older->epoch == frame.epoch && middle->epoch == frame.epoch &&
                older->serial + 1 == middle->serial && middle->serial + 1 == frame.serial &&
                older->publication + 1 == middle->publication &&
                middle->publication + 1 == frame.publication &&
                older->color_origin_token != 0 &&
                std::uint64_t(older->color_origin_token) + 1 == middle->color_origin_token &&
                std::uint64_t(middle->color_origin_token) + 1 == frame.color_origin_token);
            const float sample = consecutive && older && middle
                ? luke_camera_separation(camera_sample(older), camera_sample(middle), camera_sample(&frame)) : 0;
            frame.calibrated_game_eye_baseline = stream.camera_units.observe(frame.epoch, frame.publication, sample);
            if (stream.previous && stream.previous->epoch == frame.epoch &&
                stream.previous->serial + 2 == frame.serial && stream.previous->publication + 2 == frame.publication)
                frame.previous_same_native_camera = dlss_native_camera_history(*stream.previous);
            if (interleaved && older) frame.previous_same_native_camera = dlss_native_camera_history(*older);
        }
        report_luke_ingress_contract(frame);
        return !late;
    } catch (...) { return false; }
}

bool begin_dlss_motion_vector_submission(std::uint32_t count,ID3D12CommandList* const* lists) noexcept {
    if(!count || !lists || !g_cancelable_snapshots.load(std::memory_order_acquire))return false;
    try {
        auto& state=registry();std::scoped_lock lock(state.mutex);
        bool marked=false;
        const auto visit=[&](const auto& operation) {
            const auto stream=[&](StreamState& value) {
                for(auto& slot:value.output_snapshots)operation(slot);
                for(auto& slot:value.snapshots)operation(slot);
                for(auto& slot:value.depth_snapshots)operation(slot);
            };
            for(auto& [unused,value]:state.streams)stream(value);
            for(auto& value:state.retired_streams)stream(value);
        };
        // No temporary vectors/allocations may fail before the original Execute.
        // Each supplied identity is queried once and compared to cached slot IDs.
        for(std::uint32_t index=0;index<count;++index) {
            const auto canonical=identity(lists[index]);
            if(!canonical) {
                // An unidentified input might own any pending copy. Keep every
                // such resource unknown, never cancelable or receipt-admissible.
                visit([&](SnapshotSlot& slot) {
                    if(slot.resource && slot.producer_command_list) {
                        if(!slot.writer_unknown) {
                            slot.writer_unknown=true;g_cancelable_snapshots.fetch_sub(1,std::memory_order_release);
                        }
                        if(slot.submission_started) {
                            slot.submission_started=false;
                            g_pending_submission_receipts.fetch_sub(1,std::memory_order_release);
                        }
                    }
                });
                return false;
            }
            visit([&](SnapshotSlot& slot) {
                if(slot.resource && !slot.writer_unknown && slot.producer_command_list && slot.producer_identity==canonical.Get()) {
                    slot.writer_unknown=true;slot.submission_started=true;
                    g_cancelable_snapshots.fetch_sub(1,std::memory_order_release);
                    g_pending_submission_receipts.fetch_add(1,std::memory_order_release);
                    marked=true;
                }
            });
        }
        if(marked)g_submission_ever_started.store(true,std::memory_order_release);
        return marked;
    }catch(...){return false;}
}

void abandon_dlss_motion_vector_submission(std::uint32_t count,ID3D12CommandList* const* lists) noexcept {
    // Do not even lazily construct the registry before the first actual marker.
    if(!count || !lists || !g_submission_ever_started.load(std::memory_order_acquire))return;
    try {
        auto& state=registry();std::scoped_lock lock(state.mutex);
        const auto visit=[&](const auto& operation) {
            const auto stream=[&](StreamState& value) {
                for(auto& slot:value.output_snapshots)operation(slot);
                for(auto& slot:value.snapshots)operation(slot);
                for(auto& slot:value.depth_snapshots)operation(slot);
            };
            for(auto& [unused,value]:state.streams)stream(value);
            for(auto& value:state.retired_streams)stream(value);
        };
        for(std::uint32_t index=0;index<count;++index) {
            const auto canonical=identity(lists[index]);
            visit([&](SnapshotSlot& slot) {
                if(slot.writer_unknown && slot.submission_started && slot.producer_command_list &&
                    (!canonical || slot.producer_identity==canonical.Get())) {
                    slot.submission_started=false;
                    g_pending_submission_receipts.fetch_sub(1,std::memory_order_release);
                }
            });
            if(!canonical)return; // unidentified failure conservatively seals every started attempt
        }
    }catch(...){}
}

void report_dlss_motion_vector_reset(ID3D12GraphicsCommandList* list) noexcept {
    if(!list || !g_cancelable_snapshots.load(std::memory_order_acquire))return;
    try {
        const auto reset_identity=identity(list);if(!reset_identity)return;
        auto& state=registry();std::scoped_lock lock(state.mutex);
        const auto contains=[&](const auto& slots) {
            return std::any_of(slots.begin(),slots.end(),[&](const auto& slot) {
                return slot.resource && !slot.writer_unknown && slot.producer_command_list &&
                    slot.producer_identity==reset_identity.Get();
            });
        };
        const auto affected=[&](const StreamState& stream) {
            return contains(stream.output_snapshots) || contains(stream.snapshots) || contains(stream.depth_snapshots);
        };
        const auto cancel=[&](StreamState& stream) {
            const auto slots=[&](auto& values) {
                for(auto& slot:values)if(slot.resource && !slot.writer_unknown && slot.producer_command_list &&
                    slot.producer_identity==reset_identity.Get()) {
                    slot.producer_identity=nullptr;slot.producer_command_list.Reset();slot.producer_fence.Reset();slot.producer_fence_value=0;
                    slot.producer_canceled=true;g_cancelable_snapshots.fetch_sub(1,std::memory_order_release);
                }
            };
            slots(stream.output_snapshots);slots(stream.snapshots);slots(stream.depth_snapshots);
        };
        const auto affected_count=std::count_if(state.streams.begin(),state.streams.end(),
            [&](const auto& entry){return affected(entry.second);});
        if(!affected_count && std::none_of(state.retired_streams.begin(),state.retired_streams.end(),affected))return;
        state.retired_streams.reserve(state.retired_streams.size()+affected_count);
        for(auto& [unused,stream]:state.streams)if(affected(stream)) {
            const auto next_epoch=stream.epoch+1;
            cancel(stream);
            state.retired_streams.push_back(std::move(stream));
            stream=StreamState{};stream.epoch=next_epoch;
        }
        for(auto& stream:state.retired_streams)cancel(stream);
        collect_retired(state);
    }catch(...){}
}

void report_dlss_motion_vector_submission(
    ID3D12CommandQueue* queue,
    std::uint32_t command_list_count,
    ID3D12CommandList* const* command_lists,bool began_before_execute) noexcept {
    if(!command_list_count || !command_lists)return;
    // Fast path for native ExecuteCommandLists hooks when no pending snapshot
    // receipts or stream retirements exist: avoid touching registry().mutex on
    // unrelated queues (e.g. compositor/OpenXR presenter threads).
    if(began_before_execute &&
        !g_pending_submission_receipts.load(std::memory_order_acquire) &&
        !g_retirement_pending.load(std::memory_order_acquire))return;
    // Legacy/manual reporters have already executed their lists. Mark them
    // without allocation before any receipt bookkeeping can throw. Native
    // reporters consume ONLY the exact pre-call markers, never copies recorded
    // reentrantly on a reset list before the outer Execute returns.
    if(!began_before_execute)begin_dlss_motion_vector_submission(command_list_count,command_lists);
    if(!queue){abandon_dlss_motion_vector_submission(command_list_count,command_lists);return;}
    try {
        auto& state = registry();
        std::scoped_lock lock(state.mutex);
        std::vector<ComPtr<IUnknown>> identities;
        bool identities_ready=false;
        const auto list_submitted = [&](IUnknown* canonical) {
            if(!canonical)return false;
            if(!identities_ready){identities=command_identities(command_list_count,command_lists);identities_ready=true;}
            return contains_identity(identities,canonical);
        };
        const auto process_stream = [&](StreamState& stream) {
            std::vector<SnapshotSlot*> submitted_slots;
            const auto inspect_slots=[&](auto& slots) {
                for(auto& slot:slots)if(slot.resource && slot.writer_unknown && slot.submission_started &&
                    slot.producer_command_list && list_submitted(slot.producer_identity))
                    submitted_slots.push_back(&slot);
            };
            inspect_slots(stream.output_snapshots);inspect_slots(stream.snapshots);inspect_slots(stream.depth_snapshots);
            for(auto* slot:submitted_slots) {
                // Any error after this point leaves a completed-attempt
                // quarantine. A later Reset or unrelated receipt cannot clear it.
                slot->submission_started=false;
                g_pending_submission_receipts.fetch_sub(1,std::memory_order_release);
            }
            const auto was_submitted = [&](const auto& frame) {
                if(!frame || !frame->producer_command_list || !list_submitted(identity(frame->producer_command_list.Get()).Get()))return false;
                const auto owns=[&](ID3D12Resource* resource) {
                    return std::any_of(submitted_slots.begin(),submitted_slots.end(),
                        [&](const auto* slot){return slot->resource.Get()==resource;});
                };
                return owns(frame->motion_vectors.Get()) && (!frame->depth || owns(frame->depth.Get()));
            };
            const bool latest_submitted = was_submitted(stream.latest);
            const bool previous_submitted = was_submitted(stream.previous);
            const bool previous2_submitted = was_submitted(stream.previous2);
            const bool origin_submitted = std::any_of(
                stream.luke_origin_history.begin(), stream.luke_origin_history.end(),
                was_submitted);
            if (!latest_submitted && !previous_submitted &&
                !previous2_submitted && !origin_submitted && submitted_slots.empty()) return;

            // The callback follows actual ExecuteCommandLists. Take the
            // allocation receipt from those submitted lists' snapshots;
            // queue.GetDevice may report a Streamline device proxy.
            ComPtr<ID3D12Device> submission_device;
            bool incompatible_devices = false;
            for(const auto* slot:submitted_slots) {
                if(!slot->allocation_device || (submission_device &&
                    !same_identity(submission_device.Get(),slot->allocation_device.Get())))incompatible_devices=true;
                else submission_device=slot->allocation_device;
            }
            const auto inspect_owner = [&](const auto& frame, bool submitted) {
                if (!submitted) return;
                if (!frame->motion_snapshot_device ||
                    (submission_device && !same_identity(submission_device.Get(),
                        frame->motion_snapshot_device.Get())) ||
                    (frame->depth && !same_identity(frame->motion_snapshot_device.Get(),
                        frame->depth_snapshot_device.Get()))) {
                    incompatible_devices = true;
                    return;
                }
                submission_device = frame->motion_snapshot_device;
            };
            inspect_owner(stream.latest, latest_submitted);
            inspect_owner(stream.previous, previous_submitted);
            inspect_owner(stream.previous2, previous2_submitted);
            for (const auto& origin : stream.luke_origin_history)
                inspect_owner(origin, was_submitted(origin));
            if (!submission_device || incompatible_devices) {
                ++state.statistics.invalid_rejections;
                state.statistics.status = DlssMotionVectorStatus::invalid_input;
                return;
            }
            const auto queue_identity=identity(queue);
            if (!stream.submission_fence || !same_identity(
                    stream.submission_fence_device.Get(), submission_device.Get()) ||
                stream.submission_fence_queue.Get()!=queue_identity.Get()) {
                ComPtr<ID3D12Fence> fence;
                if (FAILED(submission_device->CreateFence(
                        0, D3D12_FENCE_FLAG_NONE,
                        IID_PPV_ARGS(fence.GetAddressOf())))) {
                    ++state.statistics.invalid_rejections;
                    state.statistics.status = DlssMotionVectorStatus::invalid_input;
                    return;
                }
                stream.submission_fence = std::move(fence);
                stream.submission_fence_device = submission_device;
                stream.submission_fence_queue = queue_identity;
                stream.next_submission_fence_value = 1;
            }

            const std::uint64_t fence_value =
                stream.next_submission_fence_value++;
            if (FAILED(queue->Signal(stream.submission_fence.Get(), fence_value))) {
                ++state.statistics.invalid_rejections;
                state.statistics.status = DlssMotionVectorStatus::invalid_input;
                return;
            }

            for(auto* slot:submitted_slots) {
                slot->producer_fence=stream.submission_fence;
                slot->producer_fence_value=fence_value;
                slot->producer_identity=nullptr;
                slot->producer_command_list.Reset();
                slot->writer_unknown=false;
            }

            std::unordered_map<std::uint64_t,
                std::shared_ptr<const DlssMotionVectorFrame>> updated_frames;
            const auto stamp_submission = [&](auto& stored, bool submitted) {
                if (!submitted) return;
                const auto existing = updated_frames.find(stored->publication);
                if (existing != updated_frames.end()) {
                    stored = existing->second;
                    return;
                }
                auto updated = std::make_shared<DlssMotionVectorFrame>(*stored);
                updated->producer_queue = queue;
                updated->producer_command_list.Reset();
                updated->producer_fence = stream.submission_fence;
                updated->producer_fence_device = stream.submission_fence_device;
                updated->producer_fence_value = fence_value;
                updated_frames.emplace(updated->publication, updated);
                stored = std::move(updated);
            };
            stamp_submission(stream.latest, latest_submitted);
            stamp_submission(stream.previous, previous_submitted);
            stamp_submission(stream.previous2, previous2_submitted);
            for (auto& origin : stream.luke_origin_history)
                stamp_submission(origin, was_submitted(origin));
        };
        for(auto& [unused_stream_id,stream]:state.streams)process_stream(stream);
        for(auto& stream:state.retired_streams)process_stream(stream);
        if(g_retirement_pending.load(std::memory_order_acquire))collect_retired(state);
    } catch (...) {
        // The registry lock has unwound. This path allocates nothing and seals
        // pre-call markers even if receipt vectors/frame clones ran out of RAM.
        abandon_dlss_motion_vector_submission(command_list_count,command_lists);
        report_dlss_motion_vector_status(DlssMotionVectorStatus::invalid_input);
    }
}

std::shared_ptr<const DlssMotionVectorFrame> resolve_dlss_guide_publication(
    std::uint64_t stream_id, std::uint64_t publication,
    ID3D12CommandQueue* consumer,std::uint32_t* rejection) noexcept {
    if(rejection)*rejection=0;
    const auto refuse=[&](std::uint32_t reason)->std::shared_ptr<const DlssMotionVectorFrame>{
        if(rejection)*rejection=reason;return {};
    };
    try {
        if (!g_tracking_enabled.load(std::memory_order_acquire) || !publication || !consumer) return refuse(1);
        auto& state=registry(); std::scoped_lock lock(state.mutex);
        const auto found=state.streams.find(stream_id);
        if (found==state.streams.end()) return refuse(2);
        const auto& frame=found->second.latest;
        if (!frame || frame->publication!=publication) return refuse(3);
        if (!frame->producer_fence || !frame->producer_fence_value) return refuse(4);
        // Submission already proved this exact queue could Signal this fence.
        // REAL VR can expose a different GetDevice identity afterward. As with
        // the stereo/token resolvers, requalify and Wait only for another queue;
        // an adapter match or an unsubmitted publication never authorizes it.
        if (!same_identity(frame->producer_queue.Get(),consumer)) {
            if (!same_device(frame->producer_fence.Get(),consumer)) return refuse(5);
            if (FAILED(consumer->Wait(frame->producer_fence.Get(),frame->producer_fence_value))) return refuse(6);
        }
        return frame;
    } catch (...) { return refuse(7); }
}

// The tangents of a view's image edges from its projection: x's left edge
// at NDC -1, its right at +1, the top row at y +1, the bottom at -1. Either
// vector convention: off-centre terms sit in the third row for row vectors
// (D3D, w = z * m[2][3]) and in the third column for column vectors (w =
// m[3][2] * z); w's sign is the handedness. A view direction with tangent t
// and depth d > 0 has z = sign(w) d, so NDC = (t m00 + sign(w) offset) /
// |w|, and t = (NDC |w| - sign(w) offset) / m00.
DlssViewGeometry dlss_view_geometry(
    const DlssMotionVectorFrame& frame, DlssViewAxes axes) noexcept {
    if (!frame.camera_matrices_valid) return {};
    const auto m = [&](std::size_t row, std::size_t column) {
        return frame.camera_view_to_clip[row * 4U + column];
    };
    for (const float value : frame.camera_view_to_clip)
        if (!std::isfinite(value)) return {};
    constexpr float kZero = 1e-6F;
    if (std::fabs(m(3, 3)) > kZero || std::fabs(m(0, 0)) < kZero || std::fabs(m(1, 1)) < kZero)
        return {};
    const bool row_offsets = std::fabs(m(2, 0)) > kZero || std::fabs(m(2, 1)) > kZero;
    const bool column_offsets = std::fabs(m(0, 2)) > kZero || std::fabs(m(1, 2)) > kZero;
    float w = 0.0F, offset_x = 0.0F, offset_y = 0.0F;
    if (row_offsets && !column_offsets) {
        w = m(2, 3); offset_x = m(2, 0); offset_y = m(2, 1);
    } else if (column_offsets && !row_offsets) {
        w = m(3, 2); offset_x = m(0, 2); offset_y = m(1, 2);
    } else if (!row_offsets && !column_offsets) {
        // Symmetric: only |w| matters, the term of magnitude one.
        w = std::fabs(std::fabs(m(2, 3)) - 1.0F) < 1e-4F ? m(2, 3)
            : std::fabs(std::fabs(m(3, 2)) - 1.0F) < 1e-4F ? m(3, 2) : 0.0F;
    }
    if (std::fabs(w) < kZero) return {};
    const float sign = w > 0.0F ? 1.0F : -1.0F;
    const float magnitude = std::fabs(w);
    // REAL VR can supply a camera with a reflected axis (e.g. down-Y).
    // Convert to XR right/up tangents as in luke_projection_ray_ndc,
    // preserving the off-axis center and the original producer matrix.
    const float focal_x = axes == DlssViewAxes::physical ? std::fabs(m(0, 0)) : m(0, 0);
    const float focal_y = axes == DlssViewAxes::physical ? std::fabs(m(1, 1)) : m(1, 1);
    DlssViewGeometry view;
    view.known = true;
    view.tan_left = (-magnitude - sign * offset_x) / focal_x;
    view.tan_right = (magnitude - sign * offset_x) / focal_x;
    view.tan_up = (magnitude - sign * offset_y) / focal_y;
    view.tan_down = (-magnitude - sign * offset_y) / focal_y;
    for (std::size_t axis = 0; axis < 3; ++axis) {
        view.position[axis] = std::isfinite(frame.camera_position[axis]) ? frame.camera_position[axis] : 0.0F;
        view.right[axis] = std::isfinite(frame.camera_right[axis]) ? frame.camera_right[axis] : 0.0F;
    }
    return view;
}

namespace {

// How far a guide's camera may fall short of an eye's field and still be
// taken to cover it: a hundredth of the field each side.
constexpr double kViewCoverTolerance = 0.01;
// A stream with a camera is recent while its newest evaluation is within
// this many publications of the newest of all: MSFS 2024's foveated
// rendering publishes four a frame, and a stream the game stopped
// evaluating (a menu's, the desktop mirror's) keeps its last frame.
constexpr std::uint64_t kMaximumViewPublicationGap = 8;

[[nodiscard]] double view_fit_error(const DlssViewGeometry& g, const DlssEyeView& eye) noexcept {
    return std::fabs(static_cast<double>(g.tan_left) - eye.tan_left) +
        std::fabs(static_cast<double>(g.tan_right) - eye.tan_right) +
        std::fabs(static_cast<double>(g.tan_up) - eye.tan_up) +
        std::fabs(static_cast<double>(g.tan_down) - eye.tan_down);
}

// A two-slice XR image can be assembled from separate DLSS textures whose
// offsets are identical. Publication order has no relationship to eye order.
[[nodiscard]] std::optional<bool> first_guide_is_left(
    const DlssMotionVectorFrame& first, const DlssMotionVectorFrame& second) noexcept {
    const auto first_offset = input_offset(first);
    const auto second_offset = input_offset(second);
    if (first_offset != second_offset) return first_offset < second_offset;
    if (!first.camera_data_valid || !second.camera_data_valid) return std::nullopt;

    const auto& a = first.camera_right;
    const auto& b = second.camera_right;
    const double a_length = std::hypot(a[0], a[1], a[2]);
    const double b_length = std::hypot(b[0], b[1], b[2]);
    const double axes_dot = std::inner_product(a.begin(), a.end(), b.begin(), 0.0);
    // Agreement of the right axes and a predominantly lateral baseline guard
    // against a degenerate camera basis or two positions along a camera move.
    constexpr double minimum_axis_alignment = 0.90;
    if (!(a_length > 0.0 && b_length > 0.0 &&
          axes_dot >= minimum_axis_alignment * a_length * b_length)) return std::nullopt;

    std::array<double, 3> delta{};
    std::array<double, 3> right{};
    for (std::size_t i = 0; i < delta.size(); ++i) {
        delta[i] = static_cast<double>(second.camera_position[i]) - first.camera_position[i];
        right[i] = a[i] / a_length + b[i] / b_length;
    }
    const double distance = std::hypot(delta[0], delta[1], delta[2]);
    if (!std::isfinite(distance) || distance <= 1e-5) return std::nullopt;
    const double lateral = std::inner_product(delta.begin(), delta.end(), right.begin(), 0.0) /
        std::hypot(right[0], right[1], right[2]);
    if (!(std::fabs(lateral) >= minimum_axis_alignment * distance))
        return std::nullopt;
    return lateral > 0.0;
}

}  // namespace

std::shared_ptr<const DlssMotionVectorFrame> place_guide_in_view(
    const DlssMotionVectorFrame& frame,
    const DlssEyeView& view,
    DlssViewAxes axes) noexcept {
    try {
        const DlssViewGeometry g = dlss_view_geometry(frame, axes);
        const double eye_width = static_cast<double>(view.tan_right) - view.tan_left;
        const double eye_height = static_cast<double>(view.tan_up) - view.tan_down;
        if (!g.known || view.x < 0 || view.y < 0 || view.width == 0 || view.height == 0 ||
            !(eye_width > 0.0) || !(eye_height > 0.0) || frame.motion_width == 0 ||
            frame.motion_height == 0) {
            return {};
        }
        // The guide's edges in the image's pixels.
        const double x0 = view.x, y0 = view.y;
        const double x1 = x0 + view.width, y1 = y0 + view.height;
        const double left = x0 + (g.tan_left - view.tan_left) / eye_width * view.width;
        const double right = x0 + (g.tan_right - view.tan_left) / eye_width * view.width;
        const double top = y0 + (view.tan_up - g.tan_up) / eye_height * view.height;
        const double bottom = y0 + (view.tan_up - g.tan_down) / eye_height * view.height;
        const double slack_x = kViewCoverTolerance * view.width;
        const double slack_y = kViewCoverTolerance * view.height;
        // Written so that a NaN refuses.
        if (!(right - left > 1.0) || !(bottom - top > 1.0) || !(left <= x0 + slack_x) ||
            !(right >= x1 - slack_x) || !(top <= y0 + slack_y) || !(bottom >= y1 - slack_y)) {
            return {};
        }
        // The vectors under the view: texel = origin + (pixel - edge) x
        // texels per pixel, kept inside the vectors where the camera falls
        // short within the tolerance.
        const double per_x = frame.motion_width / (right - left);
        const double per_y = frame.motion_height / (bottom - top);
        const double motion_left = frame.motion_x, motion_top = frame.motion_y;
        const double motion_right = motion_left + frame.motion_width;
        const double motion_bottom = motion_top + frame.motion_height;
        const double mx0 = std::clamp(motion_left + (x0 - left) * per_x, motion_left, motion_right);
        const double mx1 = std::clamp(motion_left + (x1 - left) * per_x, motion_left, motion_right);
        const double my0 = std::clamp(motion_top + (y0 - top) * per_y, motion_top, motion_bottom);
        const double my1 = std::clamp(motion_top + (y1 - top) * per_y, motion_top, motion_bottom);
        if (!(mx1 - mx0 > 0.5) || !(my1 - my0 > 0.5)) return {};
        auto placed = std::make_shared<DlssMotionVectorFrame>(frame);
        placed->output_x = static_cast<std::uint32_t>(view.x);
        placed->output_y = static_cast<std::uint32_t>(view.y);
        placed->output_width = view.width;
        placed->output_height = view.height;
        placed->placed = true;
        placed->placed_motion_rect = {static_cast<float>(mx0), static_cast<float>(my0),
            static_cast<float>(mx1 - mx0), static_cast<float>(my1 - my0)};
        return placed;
    } catch (...) {
        return {};
    }
}

std::array<std::shared_ptr<const DlssMotionVectorSet>, kDlssMotionVectorEyeCount>
resolve_view_placed_dlss_guides(
    ID3D12CommandQueue* consumer_queue,
    const std::array<DlssEyeView, kDlssMotionVectorEyeCount>& eyes,
    const std::array<std::uint64_t, kDlssMotionVectorEyeCount>& released_at,
    bool allow_inset_only) noexcept {
    std::array<std::shared_ptr<const DlssMotionVectorSet>, kDlssMotionVectorEyeCount> none{};
    try {
        if (!g_tracking_enabled.load(std::memory_order_acquire) || consumer_queue == nullptr) {
            return none;
        }
        auto& state = registry();
        std::scoped_lock lock(state.mutex);
        ++state.statistics.resolve_calls;
        std::vector<Candidate> candidates;
        std::vector<DlssViewGeometry> cameras;
        std::uint64_t newest = 0;
        for (const auto& [unused_stream_id, stream] : state.streams) {
            static_cast<void>(unused_stream_id);
            if (!stream.latest) continue;
            const auto camera = dlss_view_geometry(*stream.latest);
            if (!camera.known) continue;
            if (!same_identity(stream.latest->producer_queue.Get(), consumer_queue) &&
                !(stream.latest->producer_fence && stream.latest->producer_fence_value != 0 &&
                  same_device(stream.latest->producer_fence.Get(), consumer_queue))) continue;
            candidates.push_back({stream.first_publication, stream.latest, stream.previous, stream.previous2});
            cameras.push_back(camera);
            newest = std::max(newest, stream.latest->publication);
        }
        for (std::size_t index = candidates.size(); index-- > 0;) {
            if (newest - candidates[index].frame->publication > kMaximumViewPublicationGap) {
                candidates.erase(candidates.begin() + static_cast<std::ptrdiff_t>(index));
                cameras.erase(cameras.begin() + static_cast<std::ptrdiff_t>(index));
            }
        }
        if (candidates.empty()) return none;

        const auto frame_at_release = [](const Candidate& cand, std::uint64_t limit)
            -> std::shared_ptr<const DlssMotionVectorFrame> {
            if (!cand.frame) return {};
            if (limit == 0 || cand.frame->publication <= limit) return cand.frame;
            if (cand.previous && cand.previous->epoch == cand.frame->epoch &&
                cand.previous->publication <= limit) return cand.previous;
            return {};
        };

        // The streams whose camera covers each eye, and how well each fits.
        constexpr double kNoFit = 1e30;
        std::vector<std::array<double, kDlssMotionVectorEyeCount>> fit(
            candidates.size(), {kNoFit, kNoFit});
        std::vector<std::array<std::uint64_t, kDlssMotionVectorEyeCount>> fit_pub(
            candidates.size(), {0, 0});
        for (std::size_t index = 0; index < candidates.size(); ++index) {
            for (std::uint32_t eye = 0; eye < kDlssMotionVectorEyeCount; ++eye) {
                const auto selected = frame_at_release(candidates[index], released_at[eye]);
                if (!selected) continue;
                const auto cam = dlss_view_geometry(*selected);
                if (cam.known && place_guide_in_view(*selected, eyes[eye])) {
                    fit[index][eye] = view_fit_error(cam, eyes[eye]);
                    fit_pub[index][eye] = selected->publication;
                }
            }
        }
        // 0.2 V549: the evaluations' order against the two eyes' releases picks
        // each eye's streams before the cameras do. A game evaluates a view's
        // DLSS and then releases that view's image, so the streams whose newest
        // evaluation came before the first eye's release are that eye's, and
        // those evaluated between the two releases the other's. MSFS 2024
        // foveated on a Pimax Dream Air: both peripheries carry the same
        // symmetric field, the fit ties every frame, and the cameras' positions
        // put the eyes the wrong way round about half the time; the left eye
        // then took the right periphery's previous evaluation, the other eye's
        // vectors a frame old, and juddered alone. The cameras decide only when
        // the order says nothing: both eyes evaluated before either release, or
        // no covering stream in one of the two groups.
        constexpr std::uint8_t kNoGroup = 2;
        std::vector<std::uint8_t> group(candidates.size(), kNoGroup);
        std::uint32_t first_eye = kDlssMotionVectorEyeCount;
        if (released_at[0] != 0 && released_at[1] != 0 && released_at[0] != released_at[1]) {
            first_eye = released_at[0] < released_at[1] ? 0U : 1U;
            const std::uint64_t first_release = released_at[first_eye];
            const std::uint64_t second_release = released_at[1 - first_eye];
            for (std::size_t index = 0; index < candidates.size(); ++index) {
                const auto& cand = candidates[index];
                std::uint64_t publication = cand.frame->publication;
                // If Frame N+1 already evaluated on this stream before Frame N's
                // xrEndFrame resolved guides, classify using its Frame-N previous
                // evaluation so overlapping submissions keep by_release active
                // without ever pulling an earlier frame's opposite eye into group 0.
                if (publication > second_release && cand.previous &&
                    cand.previous->epoch == cand.frame->epoch &&
                    cand.previous->publication <= second_release &&
                    second_release - cand.previous->publication <= kMaximumViewPublicationGap) {
                    publication = cand.previous->publication;
                }
                if (publication <= first_release &&
                    first_release - publication <= kMaximumViewPublicationGap) {
                    group[index] = static_cast<std::uint8_t>(first_eye);
                } else if (publication > first_release && publication <= second_release) {
                    group[index] = static_cast<std::uint8_t>(1 - first_eye);
                }
            }
        }
        // The pair of streams, one an eye, that fits best among those allowed;
        // equal fits prefer the newer evaluations (a stream left from the frame
        // before, in the first eye's group).
        std::size_t best_left = 0, best_right = 0;
        double best = kNoFit;
        const auto search = [&](auto&& allowed) {
            best = kNoFit;
            std::uint64_t best_recency = 0;
            for (std::size_t left = 0; left < candidates.size(); ++left) {
                for (std::size_t right = 0; right < candidates.size(); ++right) {
                    if (left == right || fit[left][0] >= kNoFit || fit[right][1] >= kNoFit ||
                        !allowed(left, right)) continue;
                    const double cost = fit[left][0] + fit[right][1];
                    const std::uint64_t recency = fit_pub[left][0] + fit_pub[right][1];
                    if (cost < best - 1e-9 || (std::fabs(cost - best) <= 1e-9 && recency > best_recency)) {
                        best = cost;
                        best_recency = recency;
                        best_left = left;
                        best_right = right;
                    }
                }
            }
            return best < kNoFit;
        };
        bool by_release = false;
        if (first_eye < kDlssMotionVectorEyeCount) {
            by_release = search([&](std::size_t left, std::size_t right) {
                return group[left] == 0 && group[right] == 1;
            });
        }
        if (!by_release) {
            search([](std::size_t, std::size_t) { return true; });
        }
        const auto project_rect = [](const DlssViewGeometry& g, const DlssEyeView& view,
                                     std::array<float, 4>& out) noexcept -> bool {
            const double eye_width = static_cast<double>(view.tan_right) - view.tan_left;
            const double eye_height = static_cast<double>(view.tan_up) - view.tan_down;
            if (!g.known || view.x < 0 || view.y < 0 || view.width == 0 || view.height == 0 ||
                !(eye_width > 0.0) || !(eye_height > 0.0)) return false;
            const double left = view.x + (g.tan_left - view.tan_left) / eye_width * view.width;
            const double right = view.x + (g.tan_right - view.tan_left) / eye_width * view.width;
            const double top = view.y + (view.tan_up - g.tan_up) / eye_height * view.height;
            const double bottom = view.y + (view.tan_up - g.tan_down) / eye_height * view.height;
            const double w = right - left, h = bottom - top;
            if (!std::isfinite(left) || !std::isfinite(top) || !std::isfinite(w) || !std::isfinite(h) ||
                !(w >= 8.0) || !(h >= 8.0)) return false;
            out = {static_cast<float>(left), static_cast<float>(top),
                   static_cast<float>(w), static_cast<float>(h)};
            return true;
        };
        if (best >= kNoFit) {
            if (!allow_inset_only || candidates.size() < 2) {
                state.statistics.status = DlssMotionVectorStatus::output_not_direct;
                return none;
            }
            // Fovea-only fallback for Hybrid (e.g. Quad-View DFR where DLSS runs
            // only on the fovea pass, with no peripheral DLSS stream). Match two
            // distinct inset streams strictly inside each eye's view, with valid
            // previous frames for gaze-shift motion compensation.
            struct InsetChoice {
                bool valid{};
                std::shared_ptr<const DlssMotionVectorFrame> cur, prv;
                std::array<float, 4> cur_rect{}, prv_rect{};
                double score{};
            };
            std::vector<std::array<InsetChoice, kDlssMotionVectorEyeCount>> inset_fit(candidates.size());
            for (std::size_t idx = 0; idx < candidates.size(); ++idx) {
                const Candidate& cand = candidates[idx];
                for (std::uint32_t eye = 0; eye < kDlssMotionVectorEyeCount; ++eye) {
                    std::shared_ptr<const DlssMotionVectorFrame> cur = cand.frame;
                    std::shared_ptr<const DlssMotionVectorFrame> prv = cand.previous;
                    if (released_at[eye] != 0 && cur->publication > released_at[eye]) {
                        cur = cand.previous && cand.previous->epoch == cand.frame->epoch &&
                                cand.previous->publication <= released_at[eye]
                            ? cand.previous : nullptr;
                        prv = cand.older;
                    }
                    if (!cur || !prv || cur->reset || !cur->motion_vectors ||
                        cur->motion_width == 0 || cur->motion_height == 0 ||
                        prv->epoch != cur->epoch ||
                        (prv->serial != cur->previous_serial && prv->serial + 1 != cur->serial)) continue;
                    const DlssViewGeometry g_cur = dlss_view_geometry(*cur);
                    const DlssViewGeometry g_prv = dlss_view_geometry(*prv);
                    std::array<float, 4> cur_rect{}, prv_rect{};
                    if (!project_rect(g_cur, eyes[eye], cur_rect) ||
                        !project_rect(g_prv, eyes[eye], prv_rect)) continue;
                    if (cur_rect[2] >= static_cast<float>(eyes[eye].width) * 0.95F ||
                        cur_rect[3] >= static_cast<float>(eyes[eye].height) * 0.95F) continue;
                    const float cx = cur_rect[0] + 0.5F * cur_rect[2];
                    const float cy = cur_rect[1] + 0.5F * cur_rect[3];
                    if (cx < static_cast<float>(eyes[eye].x) ||
                        cx > static_cast<float>(eyes[eye].x) + static_cast<float>(eyes[eye].width) ||
                        cy < static_cast<float>(eyes[eye].y) ||
                        cy > static_cast<float>(eyes[eye].y) + static_cast<float>(eyes[eye].height)) continue;
                    // Reject severely clipped projections (>25% outside the eye image).
                    const float ix0 = std::max(cur_rect[0], static_cast<float>(eyes[eye].x));
                    const float iy0 = std::max(cur_rect[1], static_cast<float>(eyes[eye].y));
                    const float ix1 = std::min(cur_rect[0] + cur_rect[2],
                        static_cast<float>(eyes[eye].x) + static_cast<float>(eyes[eye].width));
                    const float iy1 = std::min(cur_rect[1] + cur_rect[3],
                        static_cast<float>(eyes[eye].y) + static_cast<float>(eyes[eye].height));
                    if (ix1 <= ix0 || iy1 <= iy0 ||
                        (ix1 - ix0) * (iy1 - iy0) < 0.75F * cur_rect[2] * cur_rect[3]) continue;
                    const double dens_x = static_cast<double>(cur->motion_width) / cur_rect[2];
                    const double dens_y = static_cast<double>(cur->motion_height) / cur_rect[3];
                    inset_fit[idx][eye] = {true, std::move(cur), std::move(prv),
                        cur_rect, prv_rect, dens_x * dens_y};
                }
            }
            std::size_t inset_left = candidates.size(), inset_right = candidates.size();
            const auto search_inset = [&](auto&& allowed) {
                inset_left = candidates.size();
                inset_right = candidates.size();
                double best_score = -1.0;
                std::uint64_t best_recency = 0;
                for (std::size_t left = 0; left < candidates.size(); ++left) {
                    if (!inset_fit[left][0].valid) continue;
                    for (std::size_t right = 0; right < candidates.size(); ++right) {
                        if (left == right || !inset_fit[right][1].valid || !allowed(left, right)) continue;
                        const double score = inset_fit[left][0].score + inset_fit[right][1].score;
                        const std::uint64_t recency =
                            inset_fit[left][0].cur->publication + inset_fit[right][1].cur->publication;
                        if (inset_left == candidates.size() || score > best_score * 1.01 ||
                            (std::fabs(score - best_score) <= best_score * 0.01 && recency > best_recency)) {
                            best_score = score;
                            best_recency = recency;
                            inset_left = left;
                            inset_right = right;
                        }
                    }
                }
                return inset_left < candidates.size() && inset_right < candidates.size();
            };
            bool inset_by_release = false;
            if (first_eye < kDlssMotionVectorEyeCount) {
                inset_by_release = search_inset([&](std::size_t left, std::size_t right) {
                    return group[left] == 0 && group[right] == 1;
                });
            }
            if (!inset_by_release && !search_inset([](std::size_t, std::size_t) { return true; })) {
                state.statistics.status = DlssMotionVectorStatus::output_not_direct;
                return none;
            }
            if (!inset_by_release && inset_fit[inset_right][0].valid && inset_fit[inset_left][1].valid) {
                const auto& cur_a = inset_fit[inset_left][0].cur;
                const auto& cur_b = inset_fit[inset_right][1].cur;
                const auto a = dlss_view_geometry(*cur_a);
                const auto b = dlss_view_geometry(*cur_b);
                const double right_x = static_cast<double>(a.right[0]) + b.right[0];
                const double right_y = static_cast<double>(a.right[1]) + b.right[1];
                const double right_z = static_cast<double>(a.right[2]) + b.right[2];
                const double diff =
                    (static_cast<double>(a.position[0]) - b.position[0]) * right_x +
                    (static_cast<double>(a.position[1]) - b.position[1]) * right_y +
                    (static_cast<double>(a.position[2]) - b.position[2]) * right_z;
                if (std::fabs(diff) > 1e-6) {
                    if (diff > 0.0) std::swap(inset_left, inset_right);
                } else {
                    const auto order = first_guide_is_left(*cur_a, *cur_b);
                    if (!order) {
                        ++state.statistics.resolve_stale_pairs;
                        state.statistics.status = DlssMotionVectorStatus::temporal_mismatch;
                        return none;
                    }
                    if (!*order) std::swap(inset_left, inset_right);
                }
            }
            std::array<std::shared_ptr<const DlssMotionVectorSet>, kDlssMotionVectorEyeCount> result{};
            const std::array<std::size_t, kDlssMotionVectorEyeCount> chosen_insets{inset_left, inset_right};
            for (std::uint32_t eye = 0; eye < kDlssMotionVectorEyeCount; ++eye) {
                const auto& choice = inset_fit[chosen_insets[eye]][eye];
                const auto& cur = choice.cur;
                if (!same_identity(cur->producer_queue.Get(), consumer_queue) &&
                    !(cur->producer_fence && cur->producer_fence_value != 0 &&
                      same_device(cur->producer_fence.Get(), consumer_queue) &&
                      SUCCEEDED(consumer_queue->Wait(cur->producer_fence.Get(),
                          cur->producer_fence_value)))) {
                    ++state.statistics.resolve_queue_mismatches;
                    state.statistics.status = DlssMotionVectorStatus::queue_mismatch; log_queue_mismatch(1);
                    return none;
                }
                auto placed = std::make_shared<DlssMotionVectorFrame>(*cur);
                placed->output_x = static_cast<std::uint32_t>(eyes[eye].x);
                placed->output_y = static_cast<std::uint32_t>(eyes[eye].y);
                placed->output_width = eyes[eye].width;
                placed->output_height = eyes[eye].height;
                placed->placed = true;
                placed->placed_motion_rect = {
                    static_cast<float>(cur->motion_x), static_cast<float>(cur->motion_y),
                    static_cast<float>(cur->motion_width), static_cast<float>(cur->motion_height)};
                auto inset_copy = std::make_shared<DlssMotionVectorFrame>(*cur);
                inset_copy->foveated_inset.reset();
                placed->foveated_inset = std::move(inset_copy);
                placed->foveated_inset_output_rect = choice.cur_rect;
                placed->foveated_inset_previous_origin = {choice.prv_rect[0], choice.prv_rect[1]};
                placed->foveated_inset_previous_extent = {choice.prv_rect[2], choice.prv_rect[3]};
                placed->foveated_inset_only = true;
                auto set = std::make_shared<DlssMotionVectorSet>();
                set->eye_count = 1;
                set->eyes[0] = std::move(placed);
                result[eye] = std::move(set);
            }
            state.statistics.matched += kDlssMotionVectorEyeCount;
            // 872 with bit 2 (4) set: fovea-only inset streams attached without periphery.
            {
                static std::uint64_t last_inset_only_key = ~0ULL;
                const std::uint64_t inset_key = 4ULL | 1ULL | 2ULL |
                    ((result[0]->eyes[0]->stream & 0xFFFFFFULL) << 8U) |
                    ((result[1]->eyes[0]->stream & 0xFFFFFFULL) << 32U);
                if (inset_key != last_inset_only_key) {
                    bridge_flight_logger().event(BridgeFlightOperation::embedded_configuration, 872,
                        inset_key,
                        static_cast<std::uint64_t>(std::lround(result[0]->eyes[0]->foveated_inset_output_rect[2])),
                        static_cast<std::uint64_t>(std::lround(result[0]->eyes[0]->foveated_inset_output_rect[3])));
                    last_inset_only_key = inset_key;
                }
            }
            {
                static std::uint64_t joins = 0;
                static std::uint64_t last_key = ~0ULL;
                const std::uint64_t key = (inset_by_release ? 1ULL : 2ULL) | 4ULL |
                    ((result[0]->eyes[0]->stream & 0xFFFFFFULL) << 8U) |
                    ((result[1]->eyes[0]->stream & 0xFFFFFFULL) << 32U);
                const std::uint64_t join = joins++;
                if (join < 16 || join % 512 == 0 || key != last_key) {
                    bridge_flight_logger().event(BridgeFlightOperation::embedded_configuration, 870,
                        key, first_eye, candidates.size());
                }
                last_key = key;
            }
            return result;
        }
        // Two cameras that fit both eyes alike (a symmetric field): the
        // camera further left is the left eye, where the releases said nothing.
        // Compare the same-frame watermark-selected cameras via delta dot mean
        // right so large world coordinates (e.g. flight sims) avoid float
        // cancellation and cross-frame aircraft motion cannot flip IPD.
        if (!by_release && fit[best_right][0] < kNoFit && fit[best_left][1] < kNoFit &&
            std::fabs((fit[best_right][0] + fit[best_left][1]) - best) < 1e-4) {
            const std::uint64_t common_limit = std::max(released_at[0], released_at[1]);
            const auto frame_a = frame_at_release(candidates[best_left], common_limit);
            const auto frame_b = frame_at_release(candidates[best_right], common_limit);
            if (!frame_a || !frame_b) {
                ++state.statistics.resolve_stale_pairs;
                state.statistics.status = DlssMotionVectorStatus::temporal_mismatch;
                return none;
            }
            const std::uint64_t pub_gap = frame_a->publication >= frame_b->publication
                ? frame_a->publication - frame_b->publication
                : frame_b->publication - frame_a->publication;
            if (pub_gap > kMaximumStereoPublicationGap) {
                ++state.statistics.resolve_stale_pairs;
                state.statistics.status = DlssMotionVectorStatus::temporal_mismatch;
                return none;
            }
            const auto a = dlss_view_geometry(*frame_a);
            const auto b = dlss_view_geometry(*frame_b);
            const double right_x = static_cast<double>(a.right[0]) + b.right[0];
            const double right_y = static_cast<double>(a.right[1]) + b.right[1];
            const double right_z = static_cast<double>(a.right[2]) + b.right[2];
            const double diff =
                (static_cast<double>(a.position[0]) - b.position[0]) * right_x +
                (static_cast<double>(a.position[1]) - b.position[1]) * right_y +
                (static_cast<double>(a.position[2]) - b.position[2]) * right_z;
            if (!(std::fabs(diff) > 1e-6)) {
                ++state.statistics.resolve_stale_pairs;
                state.statistics.status = DlssMotionVectorStatus::temporal_mismatch;
                return none;
            }
            if (diff > 0.0) std::swap(best_left, best_right);
        }

        // Each eye's evaluation: its stream's newest by the eye's release.
        std::array<std::shared_ptr<const DlssMotionVectorSet>, kDlssMotionVectorEyeCount> result{};
        const std::array<std::size_t, kDlssMotionVectorEyeCount> chosen_streams{best_left, best_right};
        for (std::uint32_t eye = 0; eye < kDlssMotionVectorEyeCount; ++eye) {
            const Candidate& candidate = candidates[chosen_streams[eye]];
            std::shared_ptr<const DlssMotionVectorFrame> chosen = candidate.frame;
            if (released_at[eye] != 0 && chosen->publication > released_at[eye]) {
                chosen = candidate.previous && candidate.previous->epoch == candidate.frame->epoch &&
                        candidate.previous->publication <= released_at[eye]
                    ? candidate.previous : nullptr;
            }
            auto placed = chosen ? place_guide_in_view(*chosen, eyes[eye]) : nullptr;
            if (!placed) {
                ++state.statistics.resolve_stale_pairs;
                state.statistics.status = DlssMotionVectorStatus::temporal_mismatch;
                return none;
            }
            // In OFXR-BRIDGE a CPU publication is not a cross-queue receipt.
            if (!same_identity(chosen->producer_queue.Get(), consumer_queue) &&
                !(chosen->producer_fence && chosen->producer_fence_value != 0 &&
                  same_device(chosen->producer_fence.Get(), consumer_queue) &&
                  SUCCEEDED(consumer_queue->Wait(chosen->producer_fence.Get(),
                      chosen->producer_fence_value)))) {
                ++state.statistics.resolve_queue_mismatches;
                state.statistics.status = DlssMotionVectorStatus::queue_mismatch; log_queue_mismatch(1);
                return none;
            }
            auto set = std::make_shared<DlssMotionVectorSet>();
            set->eye_count = 1;
            set->eyes[0] = std::move(placed);
            result[eye] = std::move(set);
        }
        // Attach each eye's higher-resolution foveated inset guide (e.g. MSFS
        // 2024 eye-tracked Quad Views) when a narrower stream sits inside the
        // eye's view with strictly finer motion-vector density and a valid
        // previous frame for gaze-shift compensation.
        const auto pos_dist2 = [](const std::array<float, 3>& a, const std::array<float, 3>& b) noexcept {
            const double dx = static_cast<double>(a[0]) - b[0];
            const double dy = static_cast<double>(a[1]) - b[1];
            const double dz = static_cast<double>(a[2]) - b[2];
            return dx * dx + dy * dy + dz * dz;
        };
        std::array<std::uint64_t, kDlssMotionVectorEyeCount> inset_streams{};
        for (std::uint32_t eye = 0; eye < kDlssMotionVectorEyeCount; ++eye) {
            const auto& base = *result[eye]->eyes[0];
            const auto base_mr = guide_motion_rect(base);
            const double base_density_x = base_mr[2] / std::max<double>(eyes[eye].width, 1.0);
            const double base_density_y = base_mr[3] / std::max<double>(eyes[eye].height, 1.0);
            const auto own_cam = dlss_view_geometry(base);
            const auto other_cam = dlss_view_geometry(*result[1 - eye]->eyes[0]);
            std::size_t best_inset = candidates.size();
            double best_density = 0.0;
            std::uint64_t best_pub = 0;
            std::shared_ptr<const DlssMotionVectorFrame> best_chosen, best_prev;
            std::array<float, 4> best_curr_rect{}, best_prev_rect{};
            for (std::size_t idx = 0; idx < candidates.size(); ++idx) {
                if (idx == chosen_streams[0] || idx == chosen_streams[1]) continue;
                if (by_release && group[idx] != eye) continue;
                const Candidate& cand = candidates[idx];
                std::shared_ptr<const DlssMotionVectorFrame> cur = cand.frame;
                std::shared_ptr<const DlssMotionVectorFrame> prv = cand.previous;
                if (released_at[eye] != 0 && cur->publication > released_at[eye]) {
                    cur = cand.previous && cand.previous->epoch == cand.frame->epoch &&
                            cand.previous->publication <= released_at[eye]
                        ? cand.previous : nullptr;
                    prv = cand.older;
                }
                if (!cur || !prv || cur->reset || !cur->motion_vectors ||
                    cur->motion_width == 0 || cur->motion_height == 0 ||
                    prv->epoch != cur->epoch ||
                    (prv->serial != cur->previous_serial && prv->serial + 1 != cur->serial)) continue;
                const DlssViewGeometry g_cur = dlss_view_geometry(*cur);
                const DlssViewGeometry g_prv = dlss_view_geometry(*prv);
                std::array<float, 4> cur_rect{}, prv_rect{};
                if (!project_rect(g_cur, eyes[eye], cur_rect) ||
                    !project_rect(g_prv, eyes[eye], prv_rect)) continue;
                // Must be strictly smaller than the full eye and centered inside it.
                if (cur_rect[2] >= static_cast<float>(eyes[eye].width) * 0.95F ||
                    cur_rect[3] >= static_cast<float>(eyes[eye].height) * 0.95F) continue;
                const float cx = cur_rect[0] + 0.5F * cur_rect[2];
                const float cy = cur_rect[1] + 0.5F * cur_rect[3];
                if (cx < static_cast<float>(eyes[eye].x) ||
                    cx > static_cast<float>(eyes[eye].x) + static_cast<float>(eyes[eye].width) ||
                    cy < static_cast<float>(eyes[eye].y) ||
                    cy > static_cast<float>(eyes[eye].y) + static_cast<float>(eyes[eye].height)) continue;
                // Must bring strictly finer motion-vector density than the periphery.
                const double dens_x = static_cast<double>(cur->motion_width) / cur_rect[2];
                const double dens_y = static_cast<double>(cur->motion_height) / cur_rect[3];
                if (!(dens_x > base_density_x * 1.25) || !(dens_y > base_density_y * 1.25)) continue;
                if (!by_release) {
                    const double d_own = pos_dist2(g_cur.position, own_cam.position);
                    const double d_other = pos_dist2(g_cur.position, other_cam.position);
                    if (d_own > d_other + 1e-9) continue;
                    // If positions tie (e.g. zeroed), skip ambiguous assignment.
                    if (std::fabs(d_own - d_other) <= 1e-9 &&
                        pos_dist2(own_cam.position, other_cam.position) > 1e-9) continue;
                }
                const double density = dens_x * dens_y;
                if (best_inset == candidates.size() || density > best_density * 1.01 ||
                    (std::fabs(density - best_density) <= best_density * 0.01 && cur->publication > best_pub)) {
                    best_inset = idx;
                    best_density = density;
                    best_pub = cur->publication;
                    best_chosen = std::move(cur);
                    best_prev = std::move(prv);
                    best_curr_rect = cur_rect;
                    best_prev_rect = prv_rect;
                }
            }
            if (best_inset < candidates.size() && best_chosen) {
                const bool synced = same_identity(best_chosen->producer_queue.Get(), consumer_queue) ||
                    (best_chosen->producer_fence && best_chosen->producer_fence_value != 0 &&
                     same_device(best_chosen->producer_fence.Get(), consumer_queue) &&
                     SUCCEEDED(consumer_queue->Wait(best_chosen->producer_fence.Get(),
                         best_chosen->producer_fence_value)));
                if (synced) {
                    auto mutable_base = std::make_shared<DlssMotionVectorFrame>(base);
                    auto inset_copy = std::make_shared<DlssMotionVectorFrame>(*best_chosen);
                    inset_copy->foveated_inset.reset();
                    mutable_base->foveated_inset = std::move(inset_copy);
                    mutable_base->foveated_inset_output_rect = best_curr_rect;
                    mutable_base->foveated_inset_previous_origin = {best_prev_rect[0], best_prev_rect[1]};
                    mutable_base->foveated_inset_previous_extent = {best_prev_rect[2], best_prev_rect[3]};
                    auto set = std::make_shared<DlssMotionVectorSet>(*result[eye]);
                    set->eyes[0] = std::move(mutable_base);
                    result[eye] = std::move(set);
                    inset_streams[eye] = best_chosen->stream;
                }
            }
        }
        state.statistics.matched += kDlssMotionVectorEyeCount;
        // 872: foveated inset streams attached per eye (low 24 bits left << 8 | right << 32),
        // logged on change so flight logs prove when Quad-Views insets are active.
        {
            static std::uint64_t last_inset_key = ~0ULL;
            const std::uint64_t inset_key =
                ((inset_streams[0] & 0xFFFFFFULL) << 8U) |
                ((inset_streams[1] & 0xFFFFFFULL) << 32U) |
                (inset_streams[0] ? 1ULL : 0ULL) | (inset_streams[1] ? 2ULL : 0ULL);
            if (inset_key != last_inset_key && inset_key != 0ULL) {
                bridge_flight_logger().event(BridgeFlightOperation::embedded_configuration, 872,
                    inset_key,
                    inset_streams[0] ? static_cast<std::uint64_t>(std::lround(result[0]->eyes[0]->foveated_inset_output_rect[2])) : 0ULL,
                    inset_streams[0] ? static_cast<std::uint64_t>(std::lround(result[0]->eyes[0]->foveated_inset_output_rect[3])) : 0ULL);
                last_inset_key = inset_key;
            } else if (inset_key == 0ULL && last_inset_key != 0ULL && last_inset_key != ~0ULL) {
                bridge_flight_logger().event(BridgeFlightOperation::embedded_configuration, 872, 0ULL, 0ULL, 0ULL);
                last_inset_key = 0ULL;
            }
        }
        // 870: how the eyes were joined, the first 16, every 512th and each
        // change: a 1 by the releases' order, 2 by the cameras | the left
        // stream's low 24 bits << 8 | the right's << 32, b the eye released
        // first (2 none), c the streams considered.
        {
            static std::uint64_t joins = 0;
            static std::uint64_t last_key = ~0ULL;
            const std::uint64_t key = (by_release ? 1ULL : 2ULL) |
                ((candidates[best_left].frame->stream & 0xFFFFFFULL) << 8U) |
                ((candidates[best_right].frame->stream & 0xFFFFFFULL) << 32U);
            const std::uint64_t join = joins++;
            if (join < 16 || join % 512 == 0 || key != last_key) {
                bridge_flight_logger().event(BridgeFlightOperation::embedded_configuration, 870,
                    key, first_eye, candidates.size());
            }
            last_key = key;
        }
        return result;
    } catch (...) {
        return none;
    }
}

namespace {

// An output this many times smaller than the eye's view at most, and of its
// aspect to within this fraction, is that view enlarged (0.2's V537).
constexpr double kStretchLimit = 3.0;
constexpr double kStretchAspect = 0.01;

[[nodiscard]] bool enlarges_view(const DlssMotionVectorFrame& frame, const DlssEyeView& view) noexcept {
    if (view.width == 0 || view.height == 0 || frame.output_x != 0 || frame.output_y != 0 ||
        frame.output_width == 0 || frame.output_height == 0 || frame.motion_width == 0 ||
        frame.motion_height == 0)
        return false;
    if (frame.output_width >= view.width && frame.output_height >= view.height) return false;
    const double scale_x = static_cast<double>(view.width) / frame.output_width;
    const double scale_y = static_cast<double>(view.height) / frame.output_height;
    return scale_x >= 1.0 && scale_y >= 1.0 && scale_x <= kStretchLimit &&
        scale_y <= kStretchLimit && std::fabs(scale_x / scale_y - 1.0) <= kStretchAspect;
}

}  // namespace

std::array<std::shared_ptr<const DlssMotionVectorSet>, kDlssMotionVectorEyeCount>
resolve_enlarged_dlss_guides(
    ID3D12CommandQueue* consumer_queue,
    const std::array<DlssEyeView, kDlssMotionVectorEyeCount>& eyes,
    std::uint64_t released_at) noexcept {
    std::array<std::shared_ptr<const DlssMotionVectorSet>, kDlssMotionVectorEyeCount> none{};
    try {
        if (!g_tracking_enabled.load(std::memory_order_acquire) || consumer_queue == nullptr) {
            return none;
        }
        auto& state = registry();
        std::scoped_lock lock(state.mutex);
        ++state.statistics.resolve_calls;
        const auto newest = state.next_publication - 1;
        // Each stream's evaluation by the release, if it enlarges both views
        // and is recent: a stream the game stopped evaluating keeps its last.
        std::vector<std::shared_ptr<const DlssMotionVectorFrame>> chosen;
        for (const auto& [unused_stream_id, stream] : state.streams) {
            static_cast<void>(unused_stream_id);
            const auto& latest = stream.latest;
            if (!latest || newest - latest->publication > kMaximumViewPublicationGap) continue;
            if (!same_identity(latest->producer_queue.Get(), consumer_queue) &&
                !(latest->producer_fence && latest->producer_fence_value != 0 &&
                  same_device(latest->producer_fence.Get(), consumer_queue))) continue;
            if (!enlarges_view(*latest, eyes[0]) || !enlarges_view(*latest, eyes[1])) continue;
            auto frame = latest;
            if (released_at != 0 && frame->publication > released_at) {
                frame = stream.previous && stream.previous->epoch == latest->epoch &&
                        stream.previous->publication <= released_at
                    ? stream.previous : nullptr;
            }
            if (frame) chosen.push_back(std::move(frame));
        }
        // One a view: anything else is not this layout, and a third is a
        // guess.
        if (chosen.size() != kDlssMotionVectorEyeCount) {
            state.statistics.status = DlssMotionVectorStatus::output_not_direct;
            return none;
        }
        // Both eyes evaluate before the one image's release, so the release
        // cannot order them: where the inputs sit, else the evaluation order
        // (the game renders the left eye first).
        std::sort(chosen.begin(), chosen.end(), [](const auto& a, const auto& b) {
            const auto ao = input_offset(*a), bo = input_offset(*b);
            return ao != bo ? ao < bo : a->publication < b->publication;
        });
        std::array<std::shared_ptr<const DlssMotionVectorSet>, kDlssMotionVectorEyeCount> result{};
        for (std::uint32_t eye = 0; eye < kDlssMotionVectorEyeCount; ++eye) {
            const auto& frame = chosen[eye];
            // In OFXR-BRIDGE a CPU publication is not a cross-queue receipt.
            if (!same_identity(frame->producer_queue.Get(), consumer_queue) &&
                !(frame->producer_fence && frame->producer_fence_value != 0 &&
                  same_device(frame->producer_fence.Get(), consumer_queue) &&
                  SUCCEEDED(consumer_queue->Wait(frame->producer_fence.Get(),
                      frame->producer_fence_value)))) {
                ++state.statistics.resolve_queue_mismatches;
                state.statistics.status = DlssMotionVectorStatus::queue_mismatch; log_queue_mismatch(2);
                return none;
            }
            const auto& view = eyes[eye];
            auto placed = std::make_shared<DlssMotionVectorFrame>(*frame);
            placed->output_x = static_cast<std::uint32_t>(std::max(view.x, 0));
            placed->output_y = static_cast<std::uint32_t>(std::max(view.y, 0));
            placed->output_width = view.width;
            placed->output_height = view.height;
            placed->placed = true;
            placed->placed_motion_rect = {static_cast<float>(frame->motion_x),
                static_cast<float>(frame->motion_y), static_cast<float>(frame->motion_width),
                static_cast<float>(frame->motion_height)};
            auto set = std::make_shared<DlssMotionVectorSet>();
            set->eye_count = 1;
            set->eyes[0] = std::move(placed);
            result[eye] = std::move(set);
        }
        state.statistics.matched += kDlssMotionVectorEyeCount;
        return result;
    } catch (...) {
        return none;
    }
}

void report_dlss_guide_census(ID3D12CommandQueue* consumer_queue,
    std::uint32_t image_width, std::uint32_t image_height, std::uint64_t detail) noexcept {
    try {
        auto& logger = bridge_flight_logger();
        if (!logger.enabled() && !logger.ram_enabled()) return;
        auto& state = registry();
        std::scoped_lock lock(state.mutex);
        const auto newest = state.next_publication - 1;
        // 756: a the live streams << 32 | the resolver's last status, b the
        // image (width << 32 | height), c the caller's detail.
        std::uint32_t live = 0;
        for (const auto& entry : state.streams)
            if (entry.second.latest) ++live;
        logger.event(BridgeFlightOperation::presenter_transition, 756,
            (static_cast<std::uint64_t>(live) << 32) | static_cast<std::uint32_t>(state.statistics.status),
            (static_cast<std::uint64_t>(image_width) << 32) | image_height, detail);
        // 757 per stream: a the stream's low 32 bits << 32 | its motion
        // inputs' x (16 bits) << 16 | flags (1 the consumer queue or a fence
        // on its device, 2 a camera, 4 depth, 8 the newest is a reset);
        // b output width, height, motion width, height (16 bits each); c
        // the newest publication's distance behind the newest of all << 32 |
        // the stream's epoch.
        unsigned reported = 0;
        for (const auto& [stream_id, stream] : state.streams) {
            const auto& frame = stream.latest;
            if (!frame) continue;
            if (++reported > 8) break;
            const bool queue = same_identity(frame->producer_queue.Get(), consumer_queue) ||
                (frame->producer_fence && frame->producer_fence_value != 0 &&
                 same_device(frame->producer_fence.Get(), consumer_queue));
            const std::uint64_t flags = (queue ? 1U : 0U) |
                (dlss_view_geometry(*frame).known ? 2U : 0U) | (frame->depth ? 4U : 0U) |
                (frame->reset ? 8U : 0U);
            const auto bits16 = [](std::uint32_t value) {
                return static_cast<std::uint64_t>(std::min<std::uint32_t>(value, 0xFFFFU));
            };
            logger.event(BridgeFlightOperation::presenter_transition, 757,
                ((stream_id & 0xFFFFFFFFULL) << 32) | (bits16(frame->source_motion_x) << 16) | flags,
                (bits16(frame->output_width) << 48) | (bits16(frame->output_height) << 32) |
                    (bits16(frame->motion_width) << 16) | bits16(frame->motion_height),
                ((newest >= frame->publication ? newest - frame->publication : 0) << 32) |
                    (frame->epoch & 0xFFFFFFFFULL));
        }
    } catch (...) {
    }
}

std::uint64_t dlss_motion_vector_publications() noexcept {
    try {
        auto& state = registry();
        std::scoped_lock lock(state.mutex);
        return state.next_publication - 1;
    } catch (...) {
        return 0;
    }
}

DlssMotionVectorIdentity peek_dlss_motion_vector_identity(
    ID3D12CommandQueue* queue,std::uint32_t width,std::uint32_t height,
    std::uint64_t preferred_stream,std::uint64_t min_publication) noexcept {
    DlssMotionVectorIdentity out{};
    if(!queue || !g_tracking_enabled.load(std::memory_order_acquire))return out;
    try {
        auto& state=registry();std::scoped_lock lock(state.mutex);
        const auto matches=[&](const std::shared_ptr<const DlssMotionVectorFrame>& f) {
            if(!f || f->output_x || f->output_y || f->output_width!=width || f->output_height!=height)return false;
            return same_identity(f->producer_queue.Get(),queue) ||
                (f->producer_fence && f->producer_fence_value!=0 &&
                 same_device(f->producer_fence.Get(),queue));
        };
        if(preferred_stream) {
            if(const auto it=state.streams.find(preferred_stream); it!=state.streams.end()) {
                const auto& f=it->second.latest;
                if(matches(f) && f->publication>min_publication) {
                    return {f->stream,f->epoch,f->serial,f->previous_serial,f->publication,f->reset};
                }
            }
        }
        for(const auto& [id,stream]:state.streams) {
            const auto& f=stream.latest;
            if(!matches(f) || f->publication<=out.publication)continue;
            out={f->stream,f->epoch,f->serial,f->previous_serial,f->publication,f->reset};
        }
    } catch(...) {}
    return out;
}

// 0.2 V547, 869: how a swapchain-per-eye session's two untold streams went to
// an eye at its release, the first 16 and every 600th after: a the eye << 40 |
// the path << 32 | the chosen stream's low 32 bits, b the paths so far: 0
// undecided, both evaluations before either release << 32 | 1 undecided, one
// between the releases; c 2 decided, both before << 32 | 3 decided, one
// between. V548: a bit 44 where the eye took its stream's previous evaluation,
// not its newest, and the count of those so far in b's bits 48-63.
static void record_pair_path(std::uint64_t eye, unsigned path, bool behind,
    const DlssMotionVectorFrame* chosen) noexcept {
    if (chosen == nullptr || path > 3) return;
    static std::array<std::atomic<std::uint64_t>, 4> paths{};
    static std::atomic<std::uint64_t> behinds{0};
    static std::atomic<std::uint64_t> records{0};
    paths[path].fetch_add(1, std::memory_order_relaxed);
    if (behind) behinds.fetch_add(1, std::memory_order_relaxed);
    const std::uint64_t record = records.fetch_add(1, std::memory_order_relaxed);
    if (record >= 16 && record % 600 != 0) return;
    const auto count = [&](unsigned index) {
        return paths[index].load(std::memory_order_relaxed) & 0xFFFFFFFFULL;
    };
    try {
        bridge_flight_logger().event(BridgeFlightOperation::embedded_configuration, 869,
            (eye << 40U) | (behind ? 1ULL << 44U : 0ULL) |
                (static_cast<std::uint64_t>(path) << 32U) | (chosen->stream & 0xFFFFFFFFULL),
            (std::min<std::uint64_t>(behinds.load(std::memory_order_relaxed), 0xFFFFULL) << 48U) |
                ((count(0) & 0xFFFFULL) << 32U) | count(1),
            (count(2) << 32U) | count(3));
    } catch (...) {
    }
}

// When the eye images' votes decide a stream pair's order. A measurement counts
// with at least kEyeOrderMinimumPixels compared; the pair is decided after
// kEyeOrderMeasurements of them and kEyeOrderVotes pixels, once one order has
// half as many votes again as the other. A head still and a scene standing
// still give no pixel where the two streams' vectors part, so no vote: the
// decision waits for motion.
constexpr std::uint64_t kEyeOrderMinimumPixels = 64;
constexpr std::uint64_t kEyeOrderMeasurements = 24;
constexpr std::uint64_t kEyeOrderVotes = 20000;

void report_dlss_eye_order(std::uint32_t eye, std::uint64_t assigned_stream,
    std::uint64_t alternate_stream, std::uint64_t assigned_votes,
    std::uint64_t alternate_votes, std::uint64_t informative) noexcept {
    try {
        if (eye > 1 || assigned_stream == alternate_stream) return;
        auto& state = registry();
        std::scoped_lock lock(state.mutex);
        // 872: a measurement, the first 64 and every 100th after: a the eye
        // << 56 | the assigned stream's low 28 bits << 28 | the alternate's,
        // b the pixels that favoured the assigned stream << 32 | the
        // alternate, c the pixels compared.
        static std::uint64_t measured = 0;
        if (measured < 64 || measured % 100 == 0) {
            bridge_flight_logger().event(BridgeFlightOperation::embedded_configuration, 872,
                (static_cast<std::uint64_t>(eye) << 56U) |
                    ((assigned_stream & 0xFFFFFFFULL) << 28U) | (alternate_stream & 0xFFFFFFFULL),
                (std::min<std::uint64_t>(assigned_votes, 0xFFFFFFFFULL) << 32U) |
                    std::min<std::uint64_t>(alternate_votes, 0xFFFFFFFFULL),
                informative);
        }
        ++measured;
        const auto key = std::minmax(assigned_stream, alternate_stream);
        auto& order = state.eye_orders[{key.first, key.second}];
        if (order.left != 0 || informative < kEyeOrderMinimumPixels) return;
        // An assigned stream that matches is this eye's; the left eye's for
        // eye 0, and for eye 1 it makes the other stream the left one.
        const std::uint64_t left_if_assigned = eye == 0 ? assigned_stream : alternate_stream;
        const std::uint64_t left_if_alternate = eye == 0 ? alternate_stream : assigned_stream;
        (left_if_assigned == key.first ? order.lower_left_votes : order.higher_left_votes) +=
            assigned_votes;
        (left_if_alternate == key.first ? order.lower_left_votes : order.higher_left_votes) +=
            alternate_votes;
        ++order.measurements;
        const std::uint64_t lower = order.lower_left_votes;
        const std::uint64_t higher = order.higher_left_votes;
        if (order.measurements < kEyeOrderMeasurements || lower + higher < kEyeOrderVotes) return;
        if (lower * 2U >= higher * 3U) {
            order.left = key.first;
        } else if (higher * 2U >= lower * 3U) {
            order.left = key.second;
        } else {
            return;
        }
        // 868: the pair's order: a the left stream, b the right, c the votes
        // for the lower stream as the left << 40 | for the higher << 16 (24
        // bits each) | the measurements (16 bits).
        bridge_flight_logger().event(BridgeFlightOperation::embedded_configuration, 868,
            order.left, order.left == key.first ? key.second : key.first,
            (std::min<std::uint64_t>(lower, 0xFFFFFFULL) << 40U) |
                (std::min<std::uint64_t>(higher, 0xFFFFFFULL) << 16U) |
                std::min<std::uint64_t>(order.measurements, 0xFFFFULL));
    } catch (...) {
    }
}

std::uint64_t dlss_eye_order_left(std::uint64_t first, std::uint64_t second) noexcept {
    try {
        auto& state = registry();
        std::scoped_lock lock(state.mutex);
        const auto key = std::minmax(first, second);
        const auto found = state.eye_orders.find({key.first, key.second});
        return found != state.eye_orders.end() ? found->second.left : 0U;
    } catch (...) {
        return 0;
    }
}

std::shared_ptr<const DlssMotionVectorSet> resolve_dlss_motion_vectors(
    ID3D12Resource* output,
    ID3D12CommandQueue* consumer_queue,
    int eye,
    std::uint64_t released_at,
    std::uint64_t other_released_at,
    DlssReleasedEyeIdentity identity,
    bool tentative) noexcept {
    try {
        if (!g_tracking_enabled.load(std::memory_order_acquire)) {
            report_dlss_motion_vector_status(DlssMotionVectorStatus::disabled);
            return {};
        }
        auto& state = registry();
        std::scoped_lock lock(state.mutex);
        // A tentative lookup only counts its failure: every status this
        // function writes is one. Restored before the lock is released.
        struct StatusRestore {
            DlssMotionVectorStatus& status;
            DlssMotionVectorStatus prior;
            bool active;
            ~StatusRestore() { if (active) status = prior; }
        } const restore{state.statistics.status, state.statistics.status, tentative};
        ++state.statistics.resolve_calls;
        if (output == nullptr || consumer_queue == nullptr) {
            ++state.statistics.invalid_rejections;
            state.statistics.status = DlssMotionVectorStatus::invalid_input;
            return {};
        }

        const auto description = output->GetDesc();
        if (description.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D) {
            ++state.statistics.invalid_rejections;
            state.statistics.status = DlssMotionVectorStatus::invalid_input;
            return {};
        }
        std::uint32_t eye_count = std::min<std::uint32_t>(
            std::max<std::uint32_t>(description.DepthOrArraySize, 1U),
            kDlssMotionVectorEyeCount);
        const bool array_stereo = description.DepthOrArraySize == kDlssMotionVectorEyeCount;
        const auto array_publication_limit = released_at ? released_at : state.next_publication - 1;

        std::vector<Candidate> candidates;
        std::uint32_t streams_with_frames = 0;
        candidates.reserve(state.streams.size());
        for (const auto& [unused_stream_id, stream] : state.streams) {
            static_cast<void>(unused_stream_id);
            Candidate candidate{stream.first_publication, stream.latest, stream.previous, stream.previous2};
            if (array_stereo && candidate.frame && candidate.frame->publication > array_publication_limit) {
                candidate.frame = std::move(candidate.previous);
                candidate.previous = std::move(candidate.older);
                if (candidate.frame && candidate.frame->publication > array_publication_limit) {
                    candidate.frame = std::move(candidate.previous);
                }
            }
            if (!candidate.frame || (array_stereo &&
                (candidate.frame->publication > array_publication_limit ||
                 array_publication_limit - candidate.frame->publication > kMaximumStereoPublicationGap))) continue;
            ++streams_with_frames;
            if (same_identity(candidate.frame->producer_queue.Get(), consumer_queue) ||
                (candidate.frame->producer_fence &&
                 candidate.frame->producer_fence_value != 0 &&
                 same_device(candidate.frame->producer_fence.Get(), consumer_queue))) {
                candidates.push_back(std::move(candidate));
            }
        }
        const auto synchronize = [&](const auto& frame) {
            if (same_identity(frame->producer_queue.Get(), consumer_queue))
                return true;
            return frame->producer_fence && frame->producer_fence_value != 0 &&
                same_device(frame->producer_fence.Get(), consumer_queue) &&
                SUCCEEDED(consumer_queue->Wait(frame->producer_fence.Get(),
                    frame->producer_fence_value));
        };

        // An evaluation whose output is this very image belongs to it,
        // whatever else matches its size.
        bool direct_match = false;
        {
            std::vector<Candidate> direct;
            for (const auto& candidate : candidates) {
                if (same_identity(candidate.frame->output.Get(), output)) {
                    direct.push_back(candidate);
                }
            }
            if (!direct.empty()) {
                candidates = std::move(direct);
                direct_match = true;
            }
        }

        // Native Stereo can place two eye viewports side by side in one
        // array-size-one XR image while DLSS keeps one persistent stream per
        // eye. Restrict the candidate set to streams whose published output is
        // exactly one horizontal half of the XR image. This excludes desktop
        // DLSS streams and leaves ordinary mono/Sync Sequential resources on
        // the existing array-size-one path.
        //
        // Only recent streams: one the game stopped evaluating keeps its
        // last frame, and a pair of those is the same stale guides every
        // frame. Cheeky Foveated DLSS switched from foveated rendering back
        // to its eye-sized streams and back again: the eye-sized pair was
        // still taken, a frame from before the switch, and DLSS-G refused
        // it as discontinuous (record 1, detail 5) for good.
        bool packed_stereo = false;
        bool aligned_packed_stereo = false;
        bool foveated_packed_stereo = false;
        bool foveated_single_eye = false;
        std::uint32_t foveated_render_eye_width = 0;
        std::uint32_t foveated_render_eye_height = 0;
        if (eye_count == 1) {
            const auto newest_publication = state.next_publication - 1;
            std::vector<Candidate> horizontal_eye_candidates;
            std::vector<Candidate> aligned_eye_candidates;
            std::vector<Candidate> foveated_eye_candidates;
            std::vector<Candidate> foveated_single_eye_candidates;
            bool has_exact_eye_candidate = false;
            horizontal_eye_candidates.reserve(candidates.size());
            const std::uint64_t half_width = description.Width / 2U;
            for (const auto& candidate : candidates) {
                const bool recent = newest_publication - candidate.frame->publication <=
                    kMaximumViewPublicationGap;
                if (recent && candidate.frame->output_x == 0 && candidate.frame->output_y == 0 &&
                    candidate.frame->output_width == description.Width &&
                    candidate.frame->output_height == description.Height) {
                    has_exact_eye_candidate = true;
                }
                if (recent &&
                    candidate.frame->output_width != 0 &&
                    candidate.frame->output_height != 0 &&
                    description.Width ==
                        static_cast<std::uint64_t>(
                            candidate.frame->output_width) * 2U &&
                    description.Height == candidate.frame->output_height) {
                    horizontal_eye_candidates.push_back(candidate);
                } else if (recent &&
                    candidate.frame->output_x == 0 && candidate.frame->output_y == 0 &&
                    candidate.frame->motion_width && candidate.frame->motion_height) {
                    // UE's eye viewport can be two pixels narrower than its
                    // DLSS output (DI2: 3798 vs 3800). Accept only a round-up
                    // to four, with two unambiguous recent mono streams.
                    // Larger/different-sized outputs are not this layout.
                    const auto rounds_to_four = [](std::uint64_t eye_dim, std::uint64_t out_dim) {
                        return eye_dim != 0 && out_dim == ((eye_dim + 3U) & ~std::uint64_t{3});
                    };
                    if (description.Width % 2U == 0 &&
                        rounds_to_four(half_width, candidate.frame->output_width) &&
                        rounds_to_four(description.Height, candidate.frame->output_height)) {
                        aligned_eye_candidates.push_back(candidate);
                    } else if (candidate.frame->motion_vectors) {
                        const auto motion_desc = candidate.frame->motion_vectors->GetDesc();
                        if (description.Width % 2U == 0 &&
                            candidate.frame->output_width >= half_width / 4U &&
                            candidate.frame->output_width <= half_width &&
                            candidate.frame->output_height >= description.Height / 4U &&
                            candidate.frame->output_height <= description.Height &&
                            (candidate.frame->output_width < half_width ||
                             candidate.frame->output_height < description.Height) &&
                            motion_desc.Width == description.Width &&
                            motion_desc.Height == description.Height) {
                            foveated_eye_candidates.push_back(candidate);
                        } else if ((eye == 0 || eye == 1) &&
                            candidate.frame->output_width >= description.Width / 4U &&
                            candidate.frame->output_width <= description.Width &&
                            candidate.frame->output_height >= description.Height / 4U &&
                            candidate.frame->output_height <= description.Height &&
                            (candidate.frame->output_width < description.Width ||
                             candidate.frame->output_height < description.Height) &&
                            motion_desc.Width == description.Width * 2U &&
                            motion_desc.Height == description.Height) {
                            foveated_single_eye_candidates.push_back(candidate);
                        }
                    }
                }
            }
            const auto try_match_foveated = [&](std::vector<Candidate>& fov_candidates,
                                                std::uint64_t eye_w,
                                                std::uint64_t motion_tex_w,
                                                bool single_eye) -> bool {
                if (fov_candidates.size() != kDlssMotionVectorEyeCount) return false;
                // Fixed-foveated upscalers (e.g. PureDark Skyrim VR / Fallout 4 VR)
                // crop a central (sX * W_eye, sY * H_eye) window out of a full
                // double-wide (2 * W_eye x H_eye) DRS motion/depth texture.
                // Both eyes' full-eye vectors still live in [0..R_eye) and
                // [R_eye..2*R_eye) x [0..R_h). Recover (R_eye, R_h) from the
                // scale ratio and symmetric crop centers and verify they agree
                // within 4 texels.
                if (fov_candidates[0].frame->source_motion_x >
                    fov_candidates[1].frame->source_motion_x) {
                    std::swap(fov_candidates[0], fov_candidates[1]);
                }
                const auto& left_f = *fov_candidates[0].frame;
                const auto& right_f = *fov_candidates[1].frame;
                if (left_f.output_width != right_f.output_width ||
                    left_f.output_height != right_f.output_height ||
                    left_f.motion_width != right_f.motion_width ||
                    left_f.motion_height != right_f.motion_height ||
                    left_f.source_motion_x >= right_f.source_motion_x) {
                    return false;
                }
                const double sx = static_cast<double>(left_f.output_width) /
                    static_cast<double>(eye_w);
                const double sy = static_cast<double>(left_f.output_height) /
                    static_cast<double>(description.Height);
                const double r_eye_scale = static_cast<double>(left_f.motion_width) / sx;
                const double r_eye_sym = 0.5 * static_cast<double>(
                    static_cast<std::uint64_t>(left_f.source_motion_x) +
                    right_f.source_motion_x + left_f.motion_width);
                const double r_h_scale = static_cast<double>(left_f.motion_height) / sy;
                const double abs_scale_x = std::abs(static_cast<double>(left_f.scale_x));
                const double abs_scale_y = std::abs(static_cast<double>(left_f.scale_y));
                if (std::abs(r_eye_scale - r_eye_sym) > 4.0) return false;
                const auto r_eye = static_cast<std::uint32_t>(std::lround(
                    (abs_scale_x > 0.0 && std::abs(abs_scale_x - r_eye_scale) <= 4.0)
                        ? abs_scale_x : r_eye_sym));
                const auto r_h = static_cast<std::uint32_t>(std::lround(
                    (abs_scale_y > 0.0 && std::abs(abs_scale_y - r_h_scale) <= 4.0)
                        ? abs_scale_y : r_h_scale));
                if (r_eye < left_f.motion_width ||
                    static_cast<std::uint64_t>(r_eye) * 2U > motion_tex_w ||
                    r_h < left_f.motion_height ||
                    r_h > description.Height ||
                    static_cast<std::uint64_t>(left_f.source_motion_x) * 2U + left_f.motion_width >=
                        static_cast<std::uint64_t>(r_eye) * 2U ||
                    static_cast<std::uint64_t>(right_f.source_motion_x) * 2U + right_f.motion_width <
                        static_cast<std::uint64_t>(r_eye) * 2U ||
                    static_cast<std::uint64_t>(right_f.source_motion_x) + right_f.motion_width >
                        motion_tex_w) {
                    return false;
                }
                candidates = std::move(fov_candidates);
                eye_count = kDlssMotionVectorEyeCount;
                packed_stereo = foveated_packed_stereo = true;
                foveated_single_eye = single_eye;
                foveated_render_eye_width = r_eye;
                foveated_render_eye_height = r_h;
                return true;
            };
            if (horizontal_eye_candidates.size() >=
                    kDlssMotionVectorEyeCount) {
                candidates = std::move(horizontal_eye_candidates);
                eye_count = kDlssMotionVectorEyeCount;
                packed_stereo = true;
            } else if (horizontal_eye_candidates.empty() &&
                       aligned_eye_candidates.size() == kDlssMotionVectorEyeCount) {
                candidates = std::move(aligned_eye_candidates);
                eye_count = kDlssMotionVectorEyeCount;
                packed_stereo = aligned_packed_stereo = true;
            } else if (horizontal_eye_candidates.empty() &&
                       aligned_eye_candidates.empty()) {
                if (!try_match_foveated(foveated_eye_candidates, half_width, description.Width, false) &&
                    !has_exact_eye_candidate) {
                    (void)try_match_foveated(
                        foveated_single_eye_candidates, description.Width, description.Width * 2U, true);
                }
            }
        }

        if (eye_count == 1) {
            // Composition/UI swapchains share the scene queue but are not the
            // upscaler output. Never attach unrelated scene guides to them.
            std::erase_if(candidates, [&](const Candidate& c) {
                return c.frame->output_x != 0 || c.frame->output_y != 0 ||
                    c.frame->output_width != description.Width ||
                    c.frame->output_height != description.Height;
            });
        }

        // A swapchain per eye, each the size of a DLSS output: every eye's
        // evaluation matches each eye's image by size, and the newest went to
        // both - with the capture at xrEndFrame, after both eyes, always the
        // eye DLSS ran last - so the other eye followed its motion, a double
        // image wherever the two eyes' motion differs. The eye this image is
        // submitted as now takes its own evaluation, in the order the stereo
        // path gives two: two streams, or the game's one stream alternating
        // eyes.
        if (!direct_match && eye_count == 1 && released_at != 0 &&
            (eye == 0 || eye == 1)) {
            // R15: evaluate an eye, then release its XR color. Resolve by
            // that release, never by an odd/even serial or discovery order.
            // Strict FSR opts into this join; AFW and packed color stay below.
            const auto stale = [&]() -> std::shared_ptr<const DlssMotionVectorSet> {
                ++state.statistics.resolve_stale_pairs;
                state.statistics.status = DlssMotionVectorStatus::temporal_mismatch;
                return {};
            };
            std::uint64_t newest_publication = 0;
            for (const auto& candidate : candidates)
                newest_publication = std::max(newest_publication, candidate.frame->publication);
            std::erase_if(candidates, [&](const Candidate& candidate) {
                return newest_publication - candidate.frame->publication >
                    kMaximumStereoPublicationGap;
            });
            if (candidates.empty()) {
                // Absence is not a temporally invalid pair. Preserve the
                // existing precise GUI/fallback reason after route switches.
                if (streams_with_frames >= eye_count) {
                    ++state.statistics.resolve_queue_mismatches;
                    state.statistics.status = DlssMotionVectorStatus::queue_mismatch; log_queue_mismatch(3);
                } else {
                    ++state.statistics.resolve_missing_streams;
                    state.statistics.status = state.statistics.published == 0
                        ? DlssMotionVectorStatus::waiting_for_dlss
                        : DlssMotionVectorStatus::output_not_direct;
                }
                return {};
            }
            std::vector<std::shared_ptr<const DlssMotionVectorFrame>> frames;
            for (const auto& candidate : candidates) {
                frames.push_back(candidate.frame);
                if (candidate.previous && candidate.previous->epoch == candidate.frame->epoch)
                    frames.push_back(candidate.previous);
            }
            std::sort(frames.begin(), frames.end(), [](const auto& a, const auto& b) {
                return a->publication > b->publication;
            });
            const auto newest_by = [&](std::uint64_t limit) {
                for (const auto& frame : frames)
                    if (frame->publication <= limit) return frame;
                return std::shared_ptr<const DlssMotionVectorFrame>{};
            };
            auto chosen = newest_by(released_at);
            // One evaluation for both eyes: each eye's own release bounds it,
            // and its serials chain frame to frame as published.
            const auto other = other_released_at && !identity.both_eyes
                ? newest_by(other_released_at) : nullptr;
            bool shared_stream = candidates.size() == 1 && !identity.both_eyes;
            // 0.2 V546-V548: two streams nothing tells apart - the same input
            // offset, no camera - go to the eyes by their measured order, first
            // seen until it is decided, and an undecided pair carries the other
            // stream for the measurement. The release only says which of the
            // eye's stream's evaluations it takes, and the later of the two
            // eyes' watermarks bounds both: the bridged releases of a frame's
            // two eyes run back to back at the game's xrEndFrame, each
            // publishing what its wait for the game's queue completed, so when
            // the second eye's wait completes the first eye's DLSS (Star Citizen
            // evaluates its eyes in either order), the first eye's evaluation
            // lands above its own watermark. An eye's own watermark would give
            // it its previous evaluation: vectors a frame older than its image,
            // a valid pair that chains, and a double image on every head move.
            // Every route takes the same order: strict FSR too, where these
            // pairs had no identity to learn and were refused for good.
            // Two separate eye-sized streams with identical input offsets:
            // first check whether OpenXR eye FOV asymmetry unambiguously
            // identifies the two Streamline cameras on Frame 1. If the headset
            // FOV is symmetric (e.g. Bigscreen Beyond) or cameras are absent,
            // fall through to V546 pixel-voting (`untold`) instead of guessing
            // from `first_publication` and permanently locking a wrong swap.
            int fov_left_candidate = -1;
            if (!identity.both_eyes && candidates.size() == 2 &&
                candidates[0].frame->stream != candidates[1].frame->stream &&
                input_offset(*candidates[0].frame) == input_offset(*candidates[1].frame) &&
                identity.has_eye_fovs) {
                const auto g0 = dlss_view_geometry(*candidates[0].frame);
                const auto g1 = dlss_view_geometry(*candidates[1].frame);
                if (g0.known && g1.known) {
                    const auto fov_err = [](const DlssViewGeometry& g, const std::array<float, 4>& f) {
                        return std::fabs(static_cast<double>(g.tan_left) - f[0]) +
                            std::fabs(static_cast<double>(g.tan_right) - f[1]) +
                            std::fabs(static_cast<double>(g.tan_up) - f[2]) +
                            std::fabs(static_cast<double>(g.tan_down) - f[3]);
                    };
                    const double direct_cost =
                        fov_err(g0, identity.eye_fov_tangents[0]) + fov_err(g1, identity.eye_fov_tangents[1]);
                    const double swapped_cost =
                        fov_err(g1, identity.eye_fov_tangents[0]) + fov_err(g0, identity.eye_fov_tangents[1]);
                    if (direct_cost + 0.02 < swapped_cost && direct_cost < 0.25) {
                        fov_left_candidate = 0;
                    } else if (swapped_cost + 0.02 < direct_cost && swapped_cost < 0.25) {
                        fov_left_candidate = 1;
                    }
                }
            }
            const bool untold = !identity.both_eyes && candidates.size() == 2 &&
                candidates[0].frame->stream != candidates[1].frame->stream &&
                input_offset(*candidates[0].frame) == input_offset(*candidates[1].frame) &&
                fov_left_candidate < 0;
            std::shared_ptr<const DlssMotionVectorFrame> alternate;
            std::uint64_t accept_limit = released_at;
            if (fov_left_candidate >= 0) {
                const std::size_t selected = static_cast<std::size_t>(
                    eye == 0 ? fov_left_candidate : 1 - fov_left_candidate);
                const Candidate& own = candidates[selected];
                const std::uint64_t limit =
                    other_released_at != 0 ? std::max(released_at, other_released_at) : released_at;
                if (own.frame->publication <= released_at) {
                    chosen = own.frame;
                } else if (own.frame->publication <= limit) {
                    chosen = own.frame;
                    accept_limit = limit;
                } else if (own.previous && own.previous->epoch == own.frame->epoch &&
                           own.previous->publication <= limit) {
                    chosen = own.previous;
                    accept_limit = limit;
                } else {
                    chosen.reset();
                }
            } else if (untold) {
                std::sort(candidates.begin(), candidates.end(),
                    [](const Candidate& a, const Candidate& b) {
                        return a.first_publication < b.first_publication;
                    });
                const auto key = std::minmax(candidates[0].frame->stream, candidates[1].frame->stream);
                const auto order = state.eye_orders.find({key.first, key.second});
                const std::uint64_t left = order != state.eye_orders.end() ? order->second.left : 0U;
                if (left != 0 && candidates[1].frame->stream == left) std::swap(candidates[0], candidates[1]);
                const std::uint64_t limit =
                    other_released_at != 0 ? std::max(released_at, other_released_at) : released_at;
                accept_limit = limit;
                const auto at_release = [&](const Candidate& candidate) {
                    return candidate.frame->publication <= limit ? candidate.frame : candidate.previous;
                };
                const bool tie = chosen && other && chosen == other;
                unsigned path = tie ? 0U : 1U;
                bool behind = false;
                if (left != 0 || tie) {
                    const Candidate& own = candidates[static_cast<std::size_t>(eye)];
                    chosen = at_release(own);
                    behind = chosen != own.frame;
                    if (left != 0) path += 2U;
                    else alternate = at_release(candidates[static_cast<std::size_t>(1 - eye)]);
                } else if (chosen) {
                    // Undecided with an evaluation between the releases: the
                    // release says which is this eye's, and the other is
                    // measured against it.
                    alternate = at_release(candidates[candidates[0].frame->stream == chosen->stream ? 1U : 0U]);
                }
                record_pair_path(static_cast<std::uint64_t>(eye), path, behind, chosen.get());
            } else if (chosen && other && chosen == other) {
                if (candidates.size() >= 2) {
                    // Both evaluated before either release. Exactly two
                    // active streams retain the legacy ordering unless strict identity is requested.
                    // A third same-size stream is ambiguous; do not guess.
                    if (candidates.size() != 2) return stale();
                    std::sort(candidates.begin(), candidates.end(),
                        [](const Candidate& a, const Candidate& b) {
                            const auto ao = input_offset(*a.frame), bo = input_offset(*b.frame);
                            return ao != bo ? ao < bo : a.first_publication < b.first_publication;
                        });
                    std::size_t selected = static_cast<std::size_t>(eye);
                    if (identity.strict && input_offset(*candidates[0].frame) ==
                            input_offset(*candidates[1].frame)) {
                        const auto known = std::find_if(candidates.begin(), candidates.end(),
                            [&](const Candidate& c) { return identity.stream != 0 &&
                                c.frame->stream == identity.stream && c.frame->epoch == identity.epoch; });
                        if (known != candidates.end())
                            selected = static_cast<std::size_t>(known - candidates.begin());
                        else if (!identity.learn_from_order) return stale();
                    }
                    const auto& candidate = candidates[selected];
                    chosen = candidate.frame->publication <= released_at
                        ? candidate.frame : candidate.previous;
                } else {
                    // One shared stream: left first when both eyes were
                    // evaluated before either release, as in upstream R15.
                    const auto later = std::find(frames.begin(), frames.end(), chosen);
                    const auto earlier = later + 1;
                    if (identity.strict) {
                        if (earlier == frames.end() || (*earlier)->stream != (*later)->stream ||
                            (*earlier)->epoch != (*later)->epoch ||
                            input_offset(**earlier) == input_offset(**later)) return stale();
                        const bool earlier_left = input_offset(**earlier) < input_offset(**later);
                        chosen = (eye == 0) == earlier_left ? *earlier : *later;
                    } else {
                        chosen = eye == 1 ? *later
                            : earlier != frames.end() ? *earlier : nullptr;
                    }
                    if (!identity.strict && chosen && eye == 0 && (chosen->stream != other->stream ||
                        chosen->epoch != other->epoch ||
                        chosen->serial + 1 != other->serial)) return stale();
                }
            }
            // Distinct release watermarks can still select the opposite
            // stream when native evaluation order changes. A known active
            // stream remains this eye's, including during an epoch reset.
            if (!untold && fov_left_candidate < 0 && identity.strict && identity.stream && chosen &&
                chosen->stream != identity.stream) {
                const auto known = std::find_if(candidates.begin(), candidates.end(),
                    [&](const Candidate& c) { return c.frame->stream == identity.stream; });
                if (known != candidates.end()) {
                    if (known->frame->epoch != identity.epoch) return stale();
                    chosen = known->frame->publication <= released_at ? known->frame : known->previous;
                    if (!chosen || chosen->epoch != identity.epoch || chosen->publication > released_at)
                        return stale();
                }
            }
            if (!chosen || frames.empty() || chosen->publication > accept_limit ||
                frames.front()->publication - chosen->publication > kMaximumStereoPublicationGap)
                return stale();
            // Strict stereo identities can select an older snapshot of this
            // eye while the other raw release watermark selects its newer
            // snapshot. That does not make two independent streams shared.
            // Preserve their actual native previous_serial; only a genuinely
            // single-stream stereo path advances this eye by two serials.
            if (!untold && other && other != chosen && (!identity.strict || candidates.size() == 1))
                shared_stream = other->stream == chosen->stream;
            // In OFXR-BRIDGE a CPU publication is not a cross-queue receipt.
            // Apply the existing synchronization check to the actual chosen
            // frame, including older snapshots selected by the watermark.
            if (!synchronize(chosen)) {
                ++state.statistics.resolve_queue_mismatches;
                state.statistics.status = DlssMotionVectorStatus::queue_mismatch; log_queue_mismatch(4);
                return {};
            }
            auto frame = std::make_shared<DlssMotionVectorFrame>(*chosen);
            if (identity.both_eyes) {
                // Each eye reads its own half, so the two eyes' guides never
                // cover the same vectors (classify_fsr_stereo_guides).
                const std::uint32_t view_width = frame->output_width / 2U;
                if (frame->output_x != 0 || frame->output_width != description.Width ||
                    frame->output_width % 2U != 0 || identity.view_half > 1 ||
                    frame->motion_width < 2 || (frame->depth && frame->depth_width < 2))
                    return stale();
                const auto half = static_cast<std::uint32_t>(eye);
                frame->output_x = identity.view_half * view_width;
                frame->output_width = view_width;
                const std::uint32_t motion_half = frame->motion_width / 2U;
                frame->motion_x += half * motion_half;
                frame->motion_width = motion_half;
                if (frame->depth) {
                    const std::uint32_t depth_half = frame->depth_width / 2U;
                    frame->depth_x += half * depth_half;
                    frame->depth_width = depth_half;
                }
            }
            if (shared_stream) {
                frame->previous_serial = frame->serial > 2 ? frame->serial - 2 : 0;
                // Strict FSR (strict && !learn_from_order) retains its existing guides
                // and queue waits; Hybrid (strict && learn_from_order) still needs the
                // opposite-eye bridge so D3D12GuideComposer composes N->N-1->N-2.
                if (!identity.strict || identity.learn_from_order) for (const auto& candidate : candidates) {
                    for (const auto& bridge : {candidate.frame, candidate.previous, candidate.older}) {
                        if (bridge && bridge->stream == chosen->stream &&
                            bridge->epoch == chosen->epoch && bridge->serial + 1 == chosen->serial &&
                            synchronize(bridge)) frame->bridge = bridge;
                    }
                }
            }
            auto result = std::make_shared<DlssMotionVectorSet>();
            result->eye_count = 1;
            result->eyes[0] = std::move(frame);
            result->eye_identity_exact = !untold && !shared_stream &&
                candidates.size() == 2 &&
                (fov_left_candidate >= 0 ||
                 input_offset(*candidates[0].frame) != input_offset(*candidates[1].frame));
            if (alternate && alternate->stream != chosen->stream && synchronize(alternate)) {
                result->alternate = std::move(alternate);
                result->resolved_eye = eye;
            }
            ++state.statistics.matched;
            return result;
        }

        if (!direct_match && eye_count == 1 &&
            (eye == 0 || eye == 1)) {
            if (candidates.size() >= 2) {
                std::sort(candidates.begin(), candidates.end(),
                    [](const Candidate& a, const Candidate& b) {
                        return a.frame->publication > b.frame->publication;
                    });
                candidates.resize(2);
                const auto newest = candidates[0].frame->publication;
                const auto oldest = candidates[1].frame->publication;
                if (newest < oldest || newest - oldest > kMaximumStereoPublicationGap) {
                    ++state.statistics.resolve_stale_pairs;
                    state.statistics.status = DlssMotionVectorStatus::temporal_mismatch;
                    return {};
                }
                for (const auto& candidate : candidates) {
                    if (!synchronize(candidate.frame)) {
                        ++state.statistics.resolve_queue_mismatches;
                        state.statistics.status = DlssMotionVectorStatus::queue_mismatch; log_queue_mismatch(5);
                        return {};
                    }
                }
                std::sort(candidates.begin(), candidates.end(),
                    [](const Candidate& a, const Candidate& b) {
                        const auto ao = input_offset(*a.frame), bo = input_offset(*b.frame);
                        if (ao != bo) return ao < bo;
                        return a.first_publication < b.first_publication;
                    });
                auto result = std::make_shared<DlssMotionVectorSet>();
                result->eye_count = 1;
                result->eyes[0] = candidates[static_cast<std::size_t>(eye)].frame;
                result->eye_identity_exact =
                    input_offset(*candidates[0].frame) != input_offset(*candidates[1].frame);
                ++state.statistics.matched;
                return result;
            }
            if (candidates.size() == 1 && streams_with_frames == 1) {
                const auto& current = candidates.front().frame;
                const auto& previous = candidates.front().previous;
                if (!previous && eye == 1) {
                    ++state.statistics.resolve_stale_pairs;
                    state.statistics.status = DlssMotionVectorStatus::temporal_mismatch;
                    return {};
                }
                if (previous && current->stream == previous->stream &&
                    current->epoch == previous->epoch &&
                    current->serial == previous->serial + 1 &&
                    current->publication > previous->publication &&
                    current->publication - previous->publication <=
                        kMaximumStereoPublicationGap) {
                    // One stream for both eyes: the odd serial is the left
                    // eye, as for alternating-eye renderers, unless the
                    // inputs say otherwise. Each eye sees every other serial.
                    const auto& odd = (current->serial & 1U) != 0 ? current : previous;
                    const auto& even = (current->serial & 1U) != 0 ? previous : current;
                    const bool swapped = input_offset(*even) < input_offset(*odd);
                    const auto& chosen = (eye == 0) != swapped ? odd : even;
                    // The chosen eye's evaluation of this frame has to be the
                    // newest or the one just before it: a left eye evaluated
                    // with the right still to come is this frame's.
                    if (!synchronize(chosen)) {
                        ++state.statistics.resolve_queue_mismatches;
                        state.statistics.status = DlssMotionVectorStatus::queue_mismatch; log_queue_mismatch(6);
                        return {};
                    }
                    if (chosen == current || (current->serial & 1U) == 0) {
                        auto frame = std::make_shared<DlssMotionVectorFrame>(*chosen);
                        frame->previous_serial = frame->serial > 2 ? frame->serial - 2 : 0;
                        auto result = std::make_shared<DlssMotionVectorSet>();
                        result->eye_count = 1;
                        result->eyes[0] = std::move(frame);
                        ++state.statistics.matched;
                        return result;
                    }
                    ++state.statistics.resolve_stale_pairs;
                    state.statistics.status = DlssMotionVectorStatus::temporal_mismatch;
                    return {};
                }
                // A reset/gap cannot turn a requested eye into whichever
                // evaluation happened last. Only a first left publication
                // may continue through the ordinary synchronized path.
                if (previous) {
                    ++state.statistics.resolve_stale_pairs;
                    state.statistics.status = DlssMotionVectorStatus::temporal_mismatch;
                    return {};
                }
            }
        }

        // Alternating-eye renderers such as Ghost of Tsushima's AER path reuse
        // one DLSS handle for both eyes. A complete stereo guide set therefore
        // consists of two consecutive publications from that single stream.
        // Even local serials close the stable eye-0/eye-1 pair; odd serials are
        // deliberately left pending until the second eye arrives.
        if (eye_count == 2 && candidates.size() == 1) {
            const auto& current = candidates.front().frame;
            const auto& previous = candidates.front().previous;
            if (previous && current->stream == previous->stream &&
                current->epoch == previous->epoch &&
                current->serial == previous->serial + 1 &&
                (current->serial & 1U) == 0 &&
                current->publication > previous->publication &&
                current->publication - previous->publication <=
                    kMaximumStereoPublicationGap &&
                synchronize(previous) && synchronize(current)) {
                const auto first_offset = input_offset(*previous);
                const auto second_offset = input_offset(*current);
                // With a single stream, a lateral camera move between two
                // evaluations does not establish a stereo baseline.
                if (array_stereo && first_offset == second_offset) {
                    ++state.statistics.invalid_rejections;
                    state.statistics.status = DlssMotionVectorStatus::invalid_input;
                    return {};
                }
                auto left = std::make_shared<DlssMotionVectorFrame>(*previous);
                auto right = std::make_shared<DlssMotionVectorFrame>(*current);
                if (second_offset < first_offset) std::swap(left, right);
                left->previous_serial = left->serial > 2 ? left->serial - 2 : 0;
                right->previous_serial = right->serial > 2 ? right->serial - 2 : 0;
                auto result = std::make_shared<DlssMotionVectorSet>();
                if (packed_stereo && identity.both_eyes && (eye == 0 || eye == 1) &&
                    identity.view_half < kDlssMotionVectorEyeCount) {
                    auto frame = eye == 0 ? std::move(left) : std::move(right);
                    frame->output_x = identity.view_half * frame->output_width;
                    result->eye_count = 1;
                    result->eyes[0] = std::move(frame);
                } else {
                    result->eye_count = 2;
                    result->array_guides_in_eye_order = array_stereo;
                    result->eyes[0] = std::move(left);
                    result->eyes[1] = std::move(right);
                }
                ++state.statistics.matched;
                return result;
            }
        }

        if (candidates.size() < eye_count) {
            if (streams_with_frames >= eye_count) {
                ++state.statistics.resolve_queue_mismatches;
                state.statistics.status = DlssMotionVectorStatus::queue_mismatch; log_queue_mismatch(7);
            } else {
                ++state.statistics.resolve_missing_streams;
                state.statistics.status = state.statistics.published == 0
                    ? DlssMotionVectorStatus::waiting_for_dlss
                    : DlssMotionVectorStatus::output_not_direct;
            }
            return {};
        }
        if (array_stereo && candidates.size() != eye_count) {
            ++state.statistics.invalid_rejections;
            state.statistics.status = DlssMotionVectorStatus::invalid_input;
            return {};
        }

        std::sort(candidates.begin(), candidates.end(), [](const Candidate& a,
                                                           const Candidate& b) {
            return a.frame->publication > b.frame->publication;
        });
        candidates.resize(eye_count);
        for (const auto& candidate : candidates) {
            if (!synchronize(candidate.frame)) {
                ++state.statistics.invalid_rejections;
                state.statistics.status = DlssMotionVectorStatus::invalid_input;
                return {};
            }
        }
        const auto newest = candidates.front().frame->publication;
        const auto oldest = candidates.back().frame->publication;
        if (newest < oldest || newest - oldest > kMaximumStereoPublicationGap) {
            ++state.statistics.resolve_stale_pairs;
            state.statistics.status = DlssMotionVectorStatus::temporal_mismatch;
            return {};
        }

        if (array_stereo) {
            const auto order = first_guide_is_left(*candidates[0].frame, *candidates[1].frame);
            if (!order) {
                ++state.statistics.invalid_rejections;
                state.statistics.status = DlssMotionVectorStatus::invalid_input;
                return {};
            }
            if (!*order) std::swap(candidates[0], candidates[1]);
        } else if (foveated_packed_stereo) {
            std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
                if (a.frame->source_motion_x != b.frame->source_motion_x)
                    return a.frame->source_motion_x < b.frame->source_motion_x;
                return a.first_publication < b.first_publication;
            });
        } else {
            std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) {
                const auto ao = input_offset(*a.frame), bo = input_offset(*b.frame);
                if (ao != bo) return ao < bo;
                return a.first_publication < b.first_publication;
            });
        }

        auto result = std::make_shared<DlssMotionVectorSet>();
        result->eye_count = eye_count;
        result->array_guides_in_eye_order = array_stereo;
        result->foveated_packed_match = foveated_packed_stereo;
        result->eye_identity_exact = direct_match || foveated_single_eye;
        const auto build_packed_eye = [&](std::uint32_t source_eye, std::uint32_t output_half) {
            auto frame = std::make_shared<DlssMotionVectorFrame>(*candidates[source_eye].frame);
            if (aligned_packed_stereo) {
                // The final packed color uses the unpadded eye viewport.
                // Crop the same right/bottom fraction of the native guide;
                // retaining its whole extent would scale motion incorrectly.
                frame->placed = frame->alignment_cropped = true;
                frame->placed_motion_rect = {static_cast<float>(frame->motion_x),
                    static_cast<float>(frame->motion_y),
                    static_cast<float>(double(frame->motion_width) * (description.Width / 2U) / frame->output_width),
                    static_cast<float>(double(frame->motion_height) * description.Height / frame->output_height)};
                frame->output_width = static_cast<std::uint32_t>(description.Width / 2U);
                frame->output_height = description.Height;
            } else if (foveated_packed_stereo) {
                const std::uint32_t orig_motion_w = frame->motion_width;
                const std::uint32_t orig_motion_h = frame->motion_height;
                const std::uint64_t expected_packed_width = foveated_single_eye
                    ? description.Width * 2U : description.Width;
                frame->output_width = foveated_single_eye
                    ? static_cast<std::uint32_t>(description.Width)
                    : static_cast<std::uint32_t>(description.Width / 2U);
                frame->output_height = description.Height;
                frame->output_y = 0;
                frame->motion_x = source_eye * foveated_render_eye_width;
                frame->motion_y = 0;
                frame->motion_width = foveated_render_eye_width;
                frame->motion_height = foveated_render_eye_height;
                if (frame->depth && frame->depth_width == orig_motion_w &&
                    frame->depth_height == orig_motion_h) {
                    const auto depth_desc = frame->depth->GetDesc();
                    if (depth_desc.Width == expected_packed_width &&
                        depth_desc.Height == description.Height) {
                        frame->depth_x = source_eye * foveated_render_eye_width;
                        frame->depth_y = 0;
                        frame->depth_width = foveated_render_eye_width;
                        frame->depth_height = foveated_render_eye_height;
                    }
                }
            }
            // Each mono producer uses local coordinates. Only the resolved
            // XR join maps color to its half; native input rects stay intact.
            frame->output_x = output_half * frame->output_width;
            return frame;
        };
        if (foveated_single_eye) {
            result->eye_count = 1;
            result->eyes[0] = build_packed_eye(static_cast<std::uint32_t>(eye), 0U);
            ++state.statistics.matched;
            return result;
        }
        if (packed_stereo && identity.both_eyes && (eye == 0 || eye == 1) &&
            identity.view_half < eye_count) {
            // Two per-eye double-wide swapchains each projecting one horizontal
            // half (e.g. OpenComposite Fallout 4 VR), with two half-width DLSS
            // streams: return this eye's single guide placed on its half so the
            // 1-view synthesizer sees eye_count == 1.
            result->eye_count = 1;
            result->eyes[0] = build_packed_eye(static_cast<std::uint32_t>(eye), identity.view_half);
            ++state.statistics.matched;
            return result;
        }
        for (std::uint32_t slot_eye = 0; slot_eye < eye_count; ++slot_eye) {
            if (packed_stereo) {
                result->eyes[slot_eye] = build_packed_eye(slot_eye, slot_eye);
            } else {
                result->eyes[slot_eye] = candidates[slot_eye].frame;
            }
        }
        ++state.statistics.matched;
        return result;
    } catch (...) {
        report_dlss_motion_vector_status(DlssMotionVectorStatus::invalid_input);
        return {};
    }
}

std::shared_ptr<const DlssMotionVectorSet> resolve_dlss_motion_vectors(
    std::uint32_t eye_count,
    ID3D12CommandQueue* consumer_queue) noexcept {
    try {
        if (!g_tracking_enabled.load(std::memory_order_acquire)) {
            report_dlss_motion_vector_status(DlssMotionVectorStatus::disabled);
            return {};
        }
        auto& state = registry();
        std::scoped_lock lock(state.mutex);
        ++state.statistics.resolve_calls;
        if (eye_count == 0 || eye_count > kDlssMotionVectorEyeCount ||
            consumer_queue == nullptr) {
            ++state.statistics.invalid_rejections;
            state.statistics.status = DlssMotionVectorStatus::invalid_input;
            return {};
        }

        std::vector<Candidate> candidates;
        std::uint32_t streams_with_frames = 0;
        candidates.reserve(state.streams.size());
        for (const auto& [unused_stream_id, stream] : state.streams) {
            static_cast<void>(unused_stream_id);
            if (!stream.latest) continue;
            ++streams_with_frames;
            if (same_identity(stream.latest->producer_queue.Get(), consumer_queue) ||
                (stream.latest->producer_fence &&
                 stream.latest->producer_fence_value != 0 &&
                 same_device(stream.latest->producer_fence.Get(), consumer_queue))) {
                candidates.push_back(
                    {stream.first_publication, stream.latest, stream.previous, stream.previous2});
            }
        }

        const auto synchronize = [&](const auto& frame) {
            if (!frame ||
                same_identity(frame->producer_queue.Get(), consumer_queue))
                return true;
            return frame->producer_fence && frame->producer_fence_value != 0 &&
                SUCCEEDED(consumer_queue->Wait(
                    frame->producer_fence.Get(), frame->producer_fence_value));
        };

        // Alternating-eye renderers such as Ghost of Tsushima's AER path reuse
        // one DLSS handle for both eyes. A complete stereo guide set therefore
        // consists of two consecutive publications from that single stream.
        // Even local serials close the stable eye-0/eye-1 pair; odd serials are
        // deliberately left pending until the second eye arrives.
        if (eye_count == 2 && candidates.size() == 1) {
            const auto& current = candidates.front().frame;
            const auto& previous = candidates.front().previous;
            if (previous && current->stream == previous->stream &&
                current->epoch == previous->epoch &&
                current->serial == previous->serial + 1 &&
                (current->serial & 1U) == 0 &&
                current->publication > previous->publication &&
                current->publication - previous->publication <=
                    kMaximumStereoPublicationGap &&
                (same_identity(previous->producer_queue.Get(), consumer_queue) ||
                 (previous->producer_fence &&
                  previous->producer_fence_value != 0 &&
                  same_device(previous->producer_fence.Get(), consumer_queue))) &&
                synchronize(previous) && synchronize(current)) {
                auto left = std::make_shared<DlssMotionVectorFrame>(*previous);
                auto right = std::make_shared<DlssMotionVectorFrame>(*current);
                left->previous_serial = left->serial > 2 ? left->serial - 2 : 0;
                right->previous_serial = right->serial > 2 ? right->serial - 2 : 0;
                auto result = std::make_shared<DlssMotionVectorSet>();
                result->eye_count = 2;
                result->eyes[0] = std::move(left);
                result->eyes[1] = std::move(right);
                ++state.statistics.matched;
                return result;
            }
        }

        if (candidates.size() < eye_count) {
            if (streams_with_frames >= eye_count) {
                ++state.statistics.resolve_queue_mismatches;
                state.statistics.status = DlssMotionVectorStatus::queue_mismatch; log_queue_mismatch(8);
            } else {
                ++state.statistics.resolve_missing_streams;
                state.statistics.status = state.statistics.published == 0
                    ? DlssMotionVectorStatus::waiting_for_dlss
                    : DlssMotionVectorStatus::output_not_direct;
            }
            return {};
        }

        std::sort(candidates.begin(), candidates.end(), [](const Candidate& a,
                                                           const Candidate& b) {
            return a.frame->publication > b.frame->publication;
        });
        candidates.resize(eye_count);
        for (const auto& candidate : candidates) {
            if (!synchronize(candidate.frame)) {
                ++state.statistics.invalid_rejections;
                state.statistics.status = DlssMotionVectorStatus::invalid_input;
                return {};
            }
        }
        const auto newest = candidates.front().frame->publication;
        const auto oldest = candidates.back().frame->publication;
        if (newest < oldest || newest - oldest > kMaximumStereoPublicationGap) {
            ++state.statistics.resolve_stale_pairs;
            state.statistics.status = DlssMotionVectorStatus::temporal_mismatch;
            return {};
        }

        // Stable first-seen stream order defines eye order. This survives any
        // post-DLSS shader passes because the association follows the two DLSS
        // evaluation streams rather than the final color resource identity.
        std::sort(candidates.begin(), candidates.end(), [](const Candidate& a,
                                                           const Candidate& b) {
            return a.first_publication < b.first_publication;
        });

        auto result = std::make_shared<DlssMotionVectorSet>();
        result->eye_count = eye_count;
        for (std::uint32_t eye = 0; eye < eye_count; ++eye) {
            result->eyes[eye] = candidates[eye].frame;
        }
        ++state.statistics.matched;
        return result;
    } catch (...) {
        report_dlss_motion_vector_status(DlssMotionVectorStatus::invalid_input);
        return {};
    }
}

std::shared_ptr<const DlssMotionVectorSet> resolve_luke_alternating_guides(
    ID3D12CommandQueue* consumer_queue) noexcept {
    try {
        if (!g_tracking_enabled.load(std::memory_order_acquire) ||
            consumer_queue == nullptr) return {};
        auto& state = registry();
        std::scoped_lock lock(state.mutex);
        ++state.statistics.resolve_calls;
        // The Luke route is admitted only with exactly one live NGX stream.
        // Never silently choose a pair from a different producer.
        if (state.streams.size() != 1) return {};
        const auto& stream = state.streams.begin()->second;
        const auto& current = stream.latest;
        const auto& previous = stream.previous;
        const auto& previous2 = stream.previous2;
        if (!previous2 || !previous || !current ||
            previous2->stream != previous->stream ||
            previous2->epoch != previous->epoch ||
            previous2->serial + 1 != previous->serial ||
            previous2->publication + 1 != previous->publication ||
            current->stream != previous->stream ||
            current->epoch != previous->epoch ||
            current->serial != previous->serial + 1 ||
            current->publication <= previous->publication ||
            current->publication - previous->publication >
                kMaximumStereoPublicationGap) return {};
        const auto compatible = [&](const auto& frame) {
            if (same_identity(frame->producer_queue.Get(), consumer_queue))
                return true;
            return frame->producer_fence && frame->producer_fence_value != 0 &&
                same_device(frame->producer_fence.Get(), consumer_queue) &&
                SUCCEEDED(consumer_queue->Wait(frame->producer_fence.Get(),
                                              frame->producer_fence_value));
        };
        if (!compatible(previous2) || !compatible(previous) ||
            !compatible(current)) return {};
        auto older = std::make_shared<DlssMotionVectorFrame>(*previous);
        auto newer = std::make_shared<DlssMotionVectorFrame>(*current);
        older->previous_serial = older->serial > 2 ? older->serial - 2 : 0;
        newer->previous_serial = newer->serial > 2 ? newer->serial - 2 : 0;
        older->previous_opposite_guide = previous2;
        newer->previous_opposite_guide = previous;
        newer->previous_same_guide = previous2;
        auto result = std::make_shared<DlssMotionVectorSet>();
        result->eye_count = 2;
        result->eyes[0] = std::move(older);
        result->eyes[1] = std::move(newer);
        ++state.statistics.matched;
        return result;
    } catch (...) {
        report_dlss_motion_vector_status(DlssMotionVectorStatus::invalid_input);
        return {};
    }
}

std::shared_ptr<const DlssMotionVectorFrame> resolve_latest_submitted_dlss_guide(
    ID3D12CommandQueue* consumer_queue,
    ID3D12Device* canonical_consumer_device) noexcept {
    try {
        if (!g_tracking_enabled.load(std::memory_order_acquire) ||
            consumer_queue == nullptr) return {};
        auto& state = registry();
        std::scoped_lock lock(state.mutex);
        const auto is_ready = [&](const std::shared_ptr<const DlssMotionVectorFrame>& frame) -> bool {
            if (!frame || !frame->depth || !frame->motion_vectors) return false;
            if (frame->producer_command_list != nullptr) return false;
            if (same_identity(frame->producer_queue.Get(), consumer_queue)) return true;
            if (!frame->producer_fence || frame->producer_fence_value == 0) return false;
            if (same_device(frame->producer_fence.Get(), consumer_queue)) return true;
            if (canonical_consumer_device && frame->producer_fence_device &&
                d3d_owner::same(frame->producer_fence_device.Get(), canonical_consumer_device)) {
                return true;
            }
            return false;
        };
        std::shared_ptr<const DlssMotionVectorFrame> best;
        const auto consider = [&](const std::shared_ptr<const DlssMotionVectorFrame>& frame) {
            if (!is_ready(frame)) return;
            if (!best || frame->publication > best->publication) best = frame;
        };
        for (const auto& [unused_stream_id, stream] : state.streams) {
            static_cast<void>(unused_stream_id);
            consider(stream.latest);
            consider(stream.previous);
            consider(stream.previous2);
            for (auto it = stream.luke_origin_history.rbegin();
                 it != stream.luke_origin_history.rend(); ++it) {
                if (best && (*it) && (*it)->publication <= best->publication) break;
                consider(*it);
            }
        }
        return best;
    } catch (...) {
        return {};
    }
}


std::shared_ptr<const DlssMotionVectorFrame> resolve_luke_guide_token(
    std::uint32_t color_origin_token,
    ID3D12CommandQueue* consumer_queue,
    ID3D12Device* canonical_consumer_device) noexcept {
    try {
        const bool tracking = g_tracking_enabled.load(std::memory_order_acquire);
        if (!tracking || color_origin_token == 0 || consumer_queue == nullptr ||
            canonical_consumer_device == nullptr) {
            auto& state=registry();std::scoped_lock lock(state.mutex);
            report_luke_token_refusal(1,color_origin_token,state,nullptr,0,nullptr,nullptr,
                consumer_queue,canonical_consumer_device);
            return {};
        }
        auto& state = registry();
        std::scoped_lock lock(state.mutex);
        ++state.statistics.resolve_calls;
        // The protected color token is process-unique, not local to a native
        // feature handle. REAL VR can own several SR handles; an unrelated
        // startup/multipass stream must not invalidate this exact color key.
        // Resolve its one owner, then join only that owner's temporal history.
        const StreamState* owner{};
        std::uint64_t owner_stream{};
        std::size_t origin_index{};
        for (const auto& [stream_id, candidate] : state.streams) {
            for (std::size_t index = 0; index < candidate.luke_origin_history.size(); ++index) {
                if (candidate.luke_origin_history[index]->color_origin_token != color_origin_token)
                    continue;
                if (owner) {
                    ++state.statistics.invalid_rejections;
                    state.statistics.status = DlssMotionVectorStatus::invalid_input;
                    report_luke_token_refusal(2,color_origin_token,state,owner,owner_stream,
                        owner->luke_origin_history[origin_index].get(),nullptr,consumer_queue,canonical_consumer_device);
                    return {};
                }
                owner = &candidate;
                owner_stream = stream_id;
                origin_index = index;
            }
        }
        if (!owner) {
            ++state.statistics.resolve_missing_streams;
            report_luke_token_refusal(3,color_origin_token,state,nullptr,0,nullptr,nullptr,
                consumer_queue,canonical_consumer_device);
            return {};
        }
        const auto& stream = *owner;
        const auto origin = stream.luke_origin_history.begin() + origin_index;
        if (origin == stream.luke_origin_history.begin()) {
            ++state.statistics.resolve_stale_pairs;
            report_luke_token_refusal(4,color_origin_token,state,owner,owner_stream,origin->get(),nullptr,
                consumer_queue,canonical_consumer_device);
            return {};
        }
        const auto& current = *origin;
        auto previous = *std::prev(origin);
        const bool may_interleave = (!current->native_production_sequence||current->source_clock_owner) && current->publication >= 3 &&
            previous->publication + 1 != current->publication;
        const auto interleaved_middle = may_interleave
            ? protected_publication(state, current->publication - 1) : nullptr;
        const auto interleaved_older = may_interleave
            ? protected_publication(state, current->publication - 2) : nullptr;
        const bool interleaved = interleaved_frames(*current, interleaved_middle, interleaved_older);
        if (interleaved) previous = interleaved_middle;
        if (!interleaved && (current->stream != owner_stream || current->stream != previous->stream ||
            current->epoch != previous->epoch ||
            (!stream.retain_reset_origins && current->epoch != stream.epoch) ||
            previous->serial + 1 != current->serial ||
            previous->publication + 1 != current->publication)) {
            ++state.statistics.resolve_stale_pairs;
            const unsigned reason=current->stream!=owner_stream||current->stream!=previous->stream?5:
                current->epoch!=previous->epoch||(!stream.retain_reset_origins&&current->epoch!=stream.epoch)?6:
                previous->serial+1!=current->serial?7:8;
            report_luke_token_refusal(reason,color_origin_token,state,owner,owner_stream,current.get(),previous.get(),
                consumer_queue,canonical_consumer_device);
            return {};
        }
        const auto compatible = [&](const auto& frame) {
            // Only the owned snapshots enter AFW. The original SR output is
            // metadata for its color key, not a resource sampled by AFW.
            if (!guide_resource_on_device(canonical_consumer_device,*frame,
                    frame->motion_vectors.Get(),true)) {
                report_luke_token_refusal(frame==current?9:10,color_origin_token,state,owner,owner_stream,
                    current.get(),previous.get(),consumer_queue,canonical_consumer_device,S_OK,frame->publication);
                return false;
            }
            if (frame->depth && !guide_resource_on_device(canonical_consumer_device,*frame,
                    frame->depth.Get(),true)) {
                report_luke_token_refusal(11,color_origin_token,state,owner,owner_stream,current.get(),previous.get(),
                    consumer_queue,canonical_consumer_device,S_OK,frame->publication);
                return false;
            }
            if (same_identity(frame->producer_queue.Get(), consumer_queue))
                return true;
            if (!frame->producer_fence || frame->producer_fence_value == 0) {
                report_luke_token_refusal(12,color_origin_token,state,owner,owner_stream,current.get(),previous.get(),
                    consumer_queue,canonical_consumer_device,S_OK,frame->publication);
                return false;
            }
            if (!d3d_owner::same(frame->producer_fence_device.Get(),
                    canonical_consumer_device)) {
                report_luke_token_refusal(13,color_origin_token,state,owner,owner_stream,current.get(),previous.get(),
                    consumer_queue,canonical_consumer_device,S_OK,frame->publication);
                return false;
            }
            const HRESULT wait = consumer_queue->Wait(frame->producer_fence.Get(),
                frame->producer_fence_value);
            if (FAILED(wait)) {
                report_luke_token_refusal(14,color_origin_token,state,owner,owner_stream,current.get(),previous.get(),
                    consumer_queue,canonical_consumer_device,wait,frame->publication);
                return false;
            }
            return true;
        };
        if (!compatible(previous) || !compatible(current)) {
            ++state.statistics.resolve_queue_mismatches;
            state.statistics.status = DlssMotionVectorStatus::queue_mismatch; log_queue_mismatch(9);
            return {};
        }
        auto resolved = std::make_shared<DlssMotionVectorFrame>(*current);
        resolved->previous_serial = resolved->serial > 2 ? resolved->serial - 2 : 0;
        resolved->previous_opposite_guide = previous;
        if (interleaved) {
            resolved->luke_interleaved_history = true;
            resolved->previous_serial = interleaved_older->serial;
            resolved->previous_same_native_camera = dlss_native_camera_history(*interleaved_older);
            resolved->previous_same_guide = interleaved_older;
        }
        if (std::distance(stream.luke_origin_history.begin(), origin) >= 2) {
            const auto& native_previous = *std::prev(origin, 2);
            if (native_previous->stream == current->stream &&
                native_previous->epoch == current->epoch &&
                native_previous->serial + 2 == current->serial &&
                native_previous->publication + 2 == current->publication) {
                // Only its immutable CPU camera is used. Current and N-1
                // snapshots already passed the GPU compatibility checks above.
                resolved->previous_same_guide = native_previous;
            }
        }
        ++state.statistics.matched;
        return resolved;
    } catch (...) {
        report_dlss_motion_vector_status(DlssMotionVectorStatus::invalid_input);
        return {};
    }
}

void retire_consumed_luke_guides(const DlssMotionVectorFrame& frame) noexcept {
    if (!frame.raw_motion_variable_interval || frame.serial <= 4) return;
    auto& state = registry();
    std::scoped_lock lock(state.mutex);
    const auto found = state.streams.find(frame.stream);
    if (found == state.streams.end() || found->second.epoch != frame.epoch) return;
    auto& history = found->second.luke_origin_history;
    // Preserve N-1 and N-2 plus two earlier publications for a delayed eye.
    while (!history.empty() && history.front()->epoch == frame.epoch &&
           history.front()->serial < frame.serial - 4) history.pop_front();
}

std::shared_ptr<const DlssMotionVectorFrame> resolve_luke_guide_render(
    std::uint64_t stream_id, std::uint64_t epoch, std::uint64_t producer_owner,
    std::uint64_t original_render, ID3D12CommandQueue* consumer_queue,
    ID3D12Device* canonical_consumer_device, std::uint32_t producer) noexcept {
    try {
        if (!consumer_queue || !canonical_consumer_device || !stream_id || !epoch || !producer_owner ||
            !g_tracking_enabled.load(std::memory_order_acquire)) return {};
        const auto exact_render = [&](const DlssMotionVectorFrame& frame) {
            if (frame.stream != stream_id || frame.epoch != epoch) return false;
            return producer ? frame.eye_render.matches(producer, producer_owner, original_render) :
                frame.camera_frame_token_valid && frame.source_clock_owner == producer_owner &&
                    frame.source_clock_sequence == original_render;
        };
        std::uint32_t token{};
        {
            auto& state = registry();
            std::scoped_lock lock(state.mutex);
            const auto stream = state.streams.find(stream_id);
            if (stream == state.streams.end() || stream->second.epoch != epoch) return {};
            for (const auto& frame : stream->second.luke_origin_history) {
                if (!exact_render(*frame)) continue;
                if (token || !frame->color_origin_token) return {};
                token = frame->color_origin_token;
            }
        }
        // Use the same queue, device, epoch and neighbouring guide checks as
        // the pixel path. A publication that retired between lookups is a miss.
        if (token) {
            auto frame = resolve_luke_guide_token(token, consumer_queue, canonical_consumer_device);
            if (frame && exact_render(*frame) &&
                !luke_native_stream_reset(stream_id, epoch, canonical_consumer_device)) return frame;
        }
    } catch (...) {}
    return {};
}

std::shared_ptr<const DlssMotionVectorFrame> resolve_luke_guide_eye_metadata(
    const EyeGuideRenderIdentity& source,ID3D12CommandQueue* queue,ID3D12Device* device) noexcept {
    if(!source.owner||!source.producer||!queue||!device||!g_tracking_enabled.load(std::memory_order_acquire))return {};
    try {
        const auto unique=[&](const Registry& state) {
            std::shared_ptr<const DlssMotionVectorFrame> candidate;
            for(const auto& [stream_id,stream]:state.streams) {
                static_cast<void>(stream_id);
                for(const auto& frame:stream.luke_origin_history) {
                    if(frame->epoch!=stream.epoch||!frame->eye_render.direct_metadata||
                        !frame->eye_render.matches(source.producer,source.owner,source.render))continue;
                    if(candidate)return std::shared_ptr<const DlssMotionVectorFrame>{};
                    candidate=frame;
                }
            }
            return candidate;
        };
        std::shared_ptr<const DlssMotionVectorFrame> candidate;
        {
            auto& state=registry();std::scoped_lock lock(state.mutex);candidate=unique(state);
        }
        if(!candidate)return {};
        auto resolved=resolve_luke_guide_render(candidate->stream,candidate->epoch,source.owner,
            source.render,queue,device,source.producer);
        if(!resolved||resolved->publication!=candidate->publication)return {};
        // A reset, retirement or second stream may have appeared while the
        // existing resolver validated its temporal history and GPU receipts.
        auto& state=registry();std::scoped_lock lock(state.mutex);
        const auto current=unique(state);
        return current&&current->publication==resolved->publication?resolved:nullptr;
    }catch(...){return {};}
}

bool luke_native_stream_reset(std::uint64_t stream,std::uint64_t accepted_epoch,
    ID3D12Device* device) noexcept {
    try {
        if(!g_tracking_enabled.load(std::memory_order_acquire)||!stream||!accepted_epoch||!device)return false;
        auto& state=registry();std::scoped_lock lock(state.mutex);
        const auto found=state.streams.find(stream);
        if(found==state.streams.end())return false;
        const auto& s=found->second;
        return s.latest&&s.latest->camera_frame_token_valid&&s.latest->epoch>accepted_epoch&&
            guide_resource_on_device(device,*s.latest,s.latest->motion_vectors.Get(),true);
    }catch(...){return false;}
}
std::optional<LukeNativeOriginMetadata> luke_native_origin_metadata(
    std::uint32_t token,ID3D12Device* device) noexcept {
    try {
        if(!g_tracking_enabled.load(std::memory_order_acquire)||!token||!device)return {};
        auto& state=registry();std::scoped_lock lock(state.mutex);
        std::optional<LukeNativeOriginMetadata> result;
        for(const auto& [id,s]:state.streams)
            for(const auto& f:s.luke_origin_history)if(f->color_origin_token==token) {
                if(result||!f->camera_frame_token_valid||
                    !guide_resource_on_device(device,*f,f->motion_vectors.Get(),true))return {};
                result=LukeNativeOriginMetadata{id,f->epoch,f->publication,f->serial};
            }
        return result;
    }catch(...){return {};}
}
void report_dlss_motion_vector_status(DlssMotionVectorStatus status) noexcept {
    try {
        auto& state = registry();
        std::scoped_lock lock(state.mutex);
        if (status == DlssMotionVectorStatus::temporal_mismatch) {
            ++state.statistics.temporal_rejections;
        } else if (status == DlssMotionVectorStatus::invalid_input) {
            ++state.statistics.invalid_rejections;
        }
        state.statistics.status = status;
    } catch (...) {
    }
}

void report_dlss_motion_vector_use() noexcept {
    try {
        auto& state = registry();
        std::scoped_lock lock(state.mutex);
        ++state.statistics.used;
        state.statistics.last_used_publication = state.next_publication - 1;
        state.statistics.status = DlssMotionVectorStatus::used;
    } catch (...) {
    }
}

DlssMotionVectorStatistics dlss_motion_vector_statistics() noexcept {
    try {
        auto& state = registry();
        std::scoped_lock lock(state.mutex);
        return state.statistics;
    } catch (...) {
        return {};
    }
}

}  // namespace xrfg
