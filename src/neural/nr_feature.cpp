// OFXR-BRIDGE extraction from accepted OptiScaler V33034 / 6c36e598.
// Original licensing is retained in licenses/. No OptiScaler runtime dependency.
#include "nr_host.hpp"

#include <set>

#include "nr_feature.hpp"
#include "NrGuideRegion.h"
#include "NrBeforeSrContract.h"
#include "NrRetirementCadence.h"
#include "NrHistoryContract.h"
#include "NrGuideSnapshot.h"
#include "DeviceRemovalDred.h"
#include "NrForwarderContract.h"
#include "NrCommandListIdentity.h"
#include "nr_command_list_state.hpp"
#include "NrSecondPassChain.h"
#include "NrFoveatedCrop.h"
#include "NrHost.h"
#include "NrHostedModels.h"


#include "nr_codec.hpp"
#include "DlssNr_Capture.h"
#include "xrfg/foveated_bridge.hpp"
#include "xrfg/two_frame_capture.hpp"












#include <deque>
#include <mutex>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <unordered_set>

namespace
{
class DredScope
{
  public:
    DredScope(ID3D12GraphicsCommandList* commandList, const wchar_t* label)
        : _commandList(commandList), _label(label)
    {
        DredMarkers::Begin(_commandList, label);
    }

    ~DredScope()
    {
        DredMarkers::End(_commandList, _label);
    }

    DredScope(const DredScope&) = delete;
    DredScope& operator=(const DredScope&) = delete;

  private:
    ID3D12GraphicsCommandList* _commandList = nullptr;
    const wchar_t* _label = nullptr;
};

// NGX result codes, by name.
//
// A user's log recently read "init 0x-452FFFFF", which is an int formatted as hex and is
// undiagnosable by anyone. It was 0xBAD00001, FeatureNotSupported -- a complete answer, printed as
// noise. Names cost nothing and turn a bug report into a diagnosis.
const char* NgxResultName(unsigned int r)
{
    switch (r)
    {
    case 0x1: return "Success";
    case 0xBAD00001: return "FAIL_FeatureNotSupported";
    case 0xBAD00002: return "FAIL_PlatformError";
    case 0xBAD00003: return "FAIL_FeatureAlreadyExists";
    case 0xBAD00004: return "FAIL_FeatureNotFound";
    case 0xBAD00005: return "FAIL_InvalidParameter";
    case 0xBAD00006: return "FAIL_ScratchBufferTooSmall";
    case 0xBAD00007: return "FAIL_NotInitialized";
    case 0xBAD00008: return "FAIL_UnsupportedInputFormat";
    case 0xBAD00009: return "FAIL_RWFlagMissing";
    case 0xBAD0000A: return "FAIL_MissingInput";
    case 0xBAD0000B: return "FAIL_UnableToInitializeFeature";
    case 0xBAD0000C: return "FAIL_OutOfDate";
    case 0xBAD0000D: return "FAIL_OutOfGPUMemory";
    case 0xBAD0000E: return "FAIL_UnsupportedFormat";
    case 0xBAD0000F: return "FAIL_UnableToWriteToAppDataPath";
    case 0xBAD00010: return "FAIL_UnsupportedParameter";
    case 0xBAD00011: return "FAIL_Denied";
    case 0xBAD00012: return "FAIL_NotImplemented";
    default: return "unknown";
    }
}

std::optional<std::filesystem::path> FindNgxModelDll(
    const std::filesystem::path& dllDir,
    const std::filesystem::path& exeDir)
{
    const auto appDataDir = xrfg::neural_hosted::local_appdata_ofxr_dir();
    if (!appDataDir.empty())
        if (auto p = Util::FindFilePath(appDataDir, "nvngx_dlssnr.dll"))
            return p;
    if (!dllDir.empty())
        if (auto p = Util::FindFilePath(dllDir, "nvngx_dlssnr.dll"))
            return p;
    if (!exeDir.empty())
        if (auto p = Util::FindFilePath(exeDir, "nvngx_dlssnr.dll"))
            return p;
    return std::nullopt;
}

// Everything the model is reached through. The snippet refuses callers whose module path does not
// contain "nvngx.dll", so the calls are made from a small library named for exactly that reason and
// shipped beside OFXR; see nvngx.dll_dlssnr.dll.
using PFN_NrCreate = void*(__cdecl*) (const wchar_t*, const wchar_t*, ID3D12Device*,
                                      ID3D12GraphicsCommandList*, void*, unsigned int, unsigned int, int,
                                      float, int, float, float, float, int, int);
using PFN_NrEvaluate = int(__cdecl*) (ID3D12GraphicsCommandList*, void*, void*, ID3D12Resource*,
                                      ID3D12Resource*, ID3D12Resource*, ID3D12Resource*, unsigned int,
                                      unsigned int, unsigned int, unsigned int, int, int, float, int,
                                      float, float, float, int, float, float);
using PFN_NrRelease = void(__cdecl*) (void*);
using PFN_NrSetExtras = void(__cdecl*) (void*, float, ID3D12Resource*, ID3D12Resource*, ID3D12Resource*,
                                        unsigned int, unsigned int, unsigned int, unsigned int);
using PFN_NrSetContract = void(__cdecl*) (void*, unsigned int, unsigned int, unsigned int,
                                          unsigned int, unsigned int, int, unsigned int);
using PFN_NrSetFloatSlot = void(__cdecl*) (int);
using PFN_NrProbeFloat = void(__cdecl*) (void*, const char*, float, int);

// The caller gate is process-wide. Mutable NGX call parameters live per source handle below.
struct NrRuntime
{
    HMODULE forwarder = nullptr;
    bool forwarderReady = false;
    PFN_NrCreate create = nullptr;
    PFN_NrEvaluate evaluate = nullptr;
    PFN_NrRelease release = nullptr;
    PFN_NrSetExtras setExtras = nullptr;
    PFN_NrSetContract setContract = nullptr;
    PFN_NrSetFloatSlot setFloatSlot = nullptr;
    PFN_NrProbeFloat probeFloat = nullptr;
    bool floatSlotKnown = false;
    int* lastInit = nullptr;
    int* lastCreate = nullptr;

    // Once the runtime itself fails there is no recovering it mid-session, and retrying every frame
    // turns a failure into a crash. Per-handle feature state lives separately below.
    bool failed = false;
    const char* reason = "";
    std::string ownedReason;
};

struct NrRetirementToken;

struct NrEvaluateParamSlot
{
    NVSDK_NGX_Parameter* params = nullptr;
    ID3D12GraphicsCommandList* lastList = nullptr;
    std::shared_ptr<NrRetirementToken> retirement;
};

// One independent model feature and scratch set per source DLSS handle. The signed feature keeps
// temporal history in its handle, so sharing one of these between two VR eyes makes every evaluate
// reproject the other eye's previous image.
struct NrModelFeature
{
    void* feature = nullptr;
    std::shared_ptr<NrHost::Host> host;
    bool HasModel() const noexcept { return feature != nullptr || host != nullptr; }

    // Creation state stays owned by the feature for its complete lifetime.
    NVSDK_NGX_Parameter* params = nullptr;

    // NGX evaluate parameters are mutable call state. Pool them by exact
    // submission retirement token rather than keying forever by raw command-list
    // pointers (engines like UE5 recycle/reallocate RHI command lists thousands
    // of times per session). Post-tonemap paths without a retirement token reuse
    // their fixed per-slot command-list identity.
    std::vector<NrEvaluateParamSlot> evaluateParams;

    ID3D12Resource* output = nullptr;
    bool reset = true;
    unsigned int builtPreset = 0;
    float builtIntensity = 0.0f;
    unsigned int builtStyle = 0;
    float builtLocalStructure = 0.0f;
    float builtLocalTone = 0.0f;
    float builtGlobalTone = 1.0f;
    float builtSkinStructure = 0.0f;
    bool builtAutoMask = false;

    // Debounce state for continuous tuning sliders so dragging Intensity /
    // Local Structure / Local Tone doesn't rebuild the vendor feature every frame.
    bool pendingTuningValid = false;
    unsigned int pendingPreset = 0;
    float pendingIntensity = 0.0f;
    unsigned int pendingStyle = 0;
    float pendingLocalStructure = 0.0f;
    float pendingLocalTone = 0.0f;
    float pendingGlobalTone = 1.0f;
    float pendingSkinStructure = 0.0f;
    bool pendingAutoMask = false;
    unsigned long long pendingSinceFrame = 0;
};

struct NrPerHandle : NrModelFeature
{
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    std::shared_ptr<DeviceRemovalDred::Monitor> removalMonitor;
    std::shared_ptr<DlssNr_Dx12> compose;
    // One optional feature/history per source handle, never shared with pass1
    // or another eye. Only these two working-size images are additional.
    std::unique_ptr<NrModelFeature> second;
    ID3D12Resource* secondClamp = nullptr;
    bool secondFailed = false, secondSucceeded = false;
    std::string secondReason;

    // The model cannot read and write one resource, so the frame is staged through these.
    ID3D12Resource* colorCopy = nullptr;
    ID3D12Resource* colorRegion = nullptr; // zero-origin staging for an atlas colour ROI
    std::array<unsigned,6> inputOrigins{};
    bool inputOriginsKnown=false;
    unsigned long long resolvedFrames=0,skippedLayouts=0;
    std::uint64_t captureSerial{};
    bool captureBeforeSr{};
    ID3D12Resource* exposure=nullptr;
    bool exposureInitialized=false;

    // The frame as the upscaler wrote it. The resolve adds the model's edit to this rather than
    // reconstructing it by inverting the tone curve, which is what turned every light in the frame into
    // a string of coloured cells.
    ID3D12Resource* hdrCopy = nullptr;

    // Pre-SR Color is not necessarily UAV-capable. Resolve there and copy back only the active rect.
    ID3D12Resource* resolveCopy = nullptr;
    ID3D12Resource* foveaFeatherCopy = nullptr;
    std::array<unsigned int, 2> foveaLockedX{};
    std::array<unsigned int, 2> foveaLockedY{};
    std::array<bool, 2> foveaLockedValid{};
    int foveaLastEye = -1;
    bool foveaLastSwap = false;
    int foveaAutoEye = -1;
    unsigned int foveaAutoW = 0;
    unsigned int foveaAutoH = 0;

    // The frame shrunk for the model, when it is working below full resolution.
    ID3D12Resource* colorSmall = nullptr;
    ID3D12Resource* depthSmall = nullptr;
    ID3D12Resource* motionSmall = nullptr;
    // Self-contained optical-flow history for non-DLSS Post-tonemap NR.
    ID3D12Resource* prevColor = nullptr;
    ID3D12Resource* flowCoarse = nullptr;
    bool prevColorValid = false;
    bool usingSyntheticGuides = false;

    unsigned int workWidth = 0;
    unsigned int workHeight = 0;

    // Private per-handle guide snapshots, typed and typeless alike. Never hand
    // mutable game motion/depth surfaces directly to the NR backend.
    ID3D12Resource* depthClone = nullptr;
    ID3D12Resource* motionClone = nullptr;

    unsigned int width = 0;
    unsigned int height = 0;
    bool sourceReset = false;
    unsigned long long sourceResetRequests = 0, lastSourceResetReport = 0;

    // Dimensions of the guides as the upscaler handed them over, kept for the present path, which runs
    // long after that call has returned.
    unsigned int guideWidth = 0;
    unsigned int guideHeight = 0;

    // How the game encodes its guides, as the game itself reports it. Captured with the guides, since
    // the finished-frame path runs long after the upscaler's call has returned.
    bool guideDepthInverted = false;
    float guideMvScaleX = 1.0f;
    float guideMvScaleY = 1.0f;

    // The values the live feature was created with, and when a difference from them was first seen.
    unsigned long long settledAt = 0;

    // Dedicated ring-buffered GPU submission state for Post-tonemap (OpenXR) NR evaluations.
    // 3 command-allocator/list slots preserve CPU/GPU overlap instead of blocking on Frame N-1.
    static constexpr std::size_t kPostTonemapSlots = 3;
    struct PostTonemapSlot {
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> allocator;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> list;
        std::uint64_t fenceValue = 0;
    };
    std::array<PostTonemapSlot, kPostTonemapSlots> postSlots{};
    std::size_t postSlotCursor = 0;
    Microsoft::WRL::ComPtr<ID3D12Fence> postFence;
    HANDLE postFenceEvent = nullptr;
    std::uint64_t postFenceValue = 0;

    // Rolling CPU stage timings (microseconds) for Post-tonemap NR diagnostics.
    struct PostCpuTiming {
        std::uint64_t samples = 0;
        std::uint64_t fenceUs = 0;
        std::uint64_t prepUs = 0;
        std::uint64_t preUs = 0;
        std::uint64_t eval1Us = 0;
        std::uint64_t eval2Us = 0;
        std::uint64_t postUs = 0;
        std::uint64_t submitUs = 0;
    } postCpu{};
};

NrRuntime g_runtime;
void SetRuntimeFailure(std::string message)
{
    g_runtime.failed = true;
    g_runtime.ownedReason = std::move(message);
    g_runtime.reason = g_runtime.ownedReason.c_str();
}
int g_capabilityFloatSlot = -1;
std::unordered_map<unsigned int, NrPerHandle> g_nrByHandle;
std::unordered_set<ID3D12Device*> g_hostedDevices;
int g_nrNextAutoEye = 0;
std::uint64_t g_successfulEvaluations = 0;
std::atomic_bool g_postTonemapActive{false};
std::atomic_bool g_nrEnabledFlag{false};
std::atomic_bool g_postTonemapFallbackActive{false};
std::atomic_uint64_t g_lastDlssSrCallMs{0};
std::atomic_uint64_t g_nrFallbackWaitStartMs{0};

void ResetPostTonemapQueue(NrPerHandle& nr) noexcept
{
    if (nr.postFence && nr.postFenceValue != 0) {
        const std::uint64_t completed = nr.postFence->GetCompletedValue();
        if (completed != UINT64_MAX && completed < nr.postFenceValue && nr.postFenceEvent) {
            if (SUCCEEDED(nr.postFence->SetEventOnCompletion(nr.postFenceValue, nr.postFenceEvent))) {
                WaitForSingleObject(nr.postFenceEvent, 250);
            }
        }
    }
    for (auto& slot : nr.postSlots) {
        slot.list.Reset();
        slot.allocator.Reset();
        slot.fenceValue = 0;
    }
    nr.postSlotCursor = 0;
    nr.postFence.Reset();
    if (nr.postFenceEvent) {
        CloseHandle(nr.postFenceEvent);
        nr.postFenceEvent = nullptr;
    }
    nr.postFenceValue = 0;
}

DXGI_FORMAT ScratchFormatForTarget(DXGI_FORMAT format) noexcept
{
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    default:
        return format;
    }
}

bool SameDeviceIdentity(ID3D12Device* expected, ID3D12Resource* resource) noexcept
{
    if (!expected || !resource) return false;
    Microsoft::WRL::ComPtr<ID3D12Device> resDevice;
    if (FAILED(resource->GetDevice(IID_PPV_ARGS(&resDevice))) || !resDevice) return false;
    Microsoft::WRL::ComPtr<IUnknown> a, b;
    if (FAILED(expected->QueryInterface(IID_PPV_ARGS(&a))) ||
        FAILED(resDevice->QueryInterface(IID_PPV_ARGS(&b)))) return false;
    return a.Get() == b.Get();
}

void CaptureSourceHistoryReset(NrPerHandle& nr, unsigned int sourceHandleId,
                               const NVSDK_NGX_Parameter* params)
{
    int sourceReset = 0;
    const bool available = params->Get(NVSDK_NGX_Parameter_Reset, &sourceReset) ==
                           NVSDK_NGX_Result_Success;
    nr.sourceReset = available && sourceReset != 0;
    nr.reset = DlssNr::NrResetWithSource(nr.reset, available, sourceReset);
    const auto* cfg = NrConfiguration::Instance();
    if (!nr.sourceReset || !(cfg->LogToFile.value_or_default() ||
                            cfg->LogToConsole.value_or_default() || cfg->LogToNGX.value_or_default()))
        return;
    ++nr.sourceResetRequests;
    const auto now = GetTickCount64();
    if (nr.lastSourceResetReport == 0 || now - nr.lastSourceResetReport >= 1000)
    {
        LOG_INFO("OFXR-BRIDGE V449 NR source history reset handle {} source_requests {} pending {}",
                 sourceHandleId, nr.sourceResetRequests, nr.reset);
        nr.lastSourceResetReport = now;
    }
}

// Retire exact submissions before reusing each feature's parameters and scratch.
// DRED stops inside NR, but does not prove the opaque vendor backend's root cause.
// Different feature histories must not add cross-eye CPU waits: V23226 prolonged
// startup instability and its backend-global retirement policy was rejected.
struct NrRetirementToken
{
    bool awaitingSubmission = true;
    bool abandoned = false;
    bool evaluated = false;
    unsigned int handle{};
    void* list{};
    unsigned long long recording{};
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    unsigned long long fenceValue = 0;
};

struct NrSubmittedFlight
{
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    unsigned long long fenceValue = 0;
    bool mustRetire = false;
    std::shared_ptr<NrRetirementToken> retirement;
};

struct NrHandleFlight
{
    // Allow up to 2 submitted evaluations in flight per handle (matching Post-tonemap's
    // multi-slot command ring) so frame N+1 can record without blocking the CPU on frame N's
    // GPU completion. Feature creation recordings still set mustRetire so creation finishes
    // on the GPU before the first evaluation.
    static constexpr std::size_t kMaxInFlightEvaluations = 2;

    bool awaitingSubmission = false;
    bool recordingRequiresRetire = false;
    ID3D12GraphicsCommandList* recordedList = nullptr;
    unsigned long long recording = 0;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    unsigned long long fenceValue = 0;
    // A retired feature/capture keeps this exact recording's completion even
    // when its native SR handle is destroyed or a later recording replaces it.
    std::shared_ptr<NrRetirementToken> retirement;
    std::deque<NrSubmittedFlight> submitted;
};

struct NrQueueFence
{
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    unsigned long long nextValue = 0;
};

std::mutex g_nrFlightMutex;
std::atomic<unsigned long long> g_nrLastSubmittedMs{0};
std::unordered_map<unsigned int, NrHandleFlight> g_nrFlights;
DlssNr::NrSubmissionLedger g_nrSubmissionLedger;
std::unordered_map<ID3D12CommandQueue*, NrQueueFence> g_nrQueueFences;
std::atomic<unsigned long long> g_nrRetirementSkips { 0 };
std::atomic<bool> g_nrRetirementSignalFailed { false };

void MarkNrRecorded(unsigned int sourceHandleId, ID3D12GraphicsCommandList* commandList,
                    bool requireImmediateRetire = false)
{
    // OFXR-BRIDGE ingress observes actual native queue submissions in every lane.
    if (commandList == nullptr)
        return;

    std::lock_guard<std::mutex> lock(g_nrFlightMutex);
    NrHandleFlight& flight = g_nrFlights[sourceHandleId];
    // Feature creation and codec dispatch belong to one exact recording. The
    // second marker must not replace the first token and strand retired state.
    if(flight.awaitingSubmission&&flight.recordedList==commandList)
    {
        flight.recordingRequiresRetire = flight.recordingRequiresRetire || requireImmediateRetire;
        return;
    }
    flight.awaitingSubmission = true;
    flight.recordingRequiresRetire = requireImmediateRetire;
    flight.recordedList = commandList;
    flight.retirement = std::make_shared<NrRetirementToken>();
    flight.recording = g_nrSubmissionLedger.Record(sourceHandleId, commandList,flight.retirement).recording;
    flight.retirement->handle=sourceHandleId;flight.retirement->list=commandList;
    flight.retirement->recording=flight.recording;
    if (NrFlightTrace::RecordingEnabled()) {
        wchar_t label[160] {};
        swprintf_s(label, L"NR_RECORD handle=%u recording=%llu", sourceHandleId, flight.recording);
        NrFlightTrace::Write("NR_RECORD", commandList, label);
    }
}

std::optional<unsigned int> g_retirementSource;
struct NrRetirementScope
{
    explicit NrRetirementScope(unsigned int handle) { g_retirementSource = handle; }
    ~NrRetirementScope() { g_retirementSource.reset(); }
};

std::shared_ptr<NrRetirementToken> CurrentRetirement()
{
    if (!g_retirementSource) return {};
    std::scoped_lock lock(g_nrFlightMutex);
    const auto found = g_nrFlights.find(*g_retirementSource);
    return found == g_nrFlights.end() ? nullptr : found->second.retirement;
}

void MarkSuccessfulNrEvaluation()
{
    if (!g_retirementSource) return;
    std::scoped_lock lock(g_nrFlightMutex);
    const auto found=g_nrFlights.find(*g_retirementSource);
    if(found!=g_nrFlights.end() && found->second.retirement)
        found->second.retirement->evaluated=true;
}

bool TokenRetired(const std::shared_ptr<NrRetirementToken>& token)
{
    if (!token) return true;
    std::scoped_lock lock(g_nrFlightMutex);
    if(token->abandoned)return true;
    return !token->awaitingSubmission && token->fence &&
        DlssNr::NrFenceRetired(token->fence->GetCompletedValue(), token->fenceValue);
}

struct NrRetirementObservation
{
    bool enabled = false, admitted = false, waited = false, pending = false;
    unsigned int handle;
    unsigned long long started = 0;
    explicit NrRetirementObservation(unsigned int source) : handle(source)
    {
        const auto* cfg = NrConfiguration::Instance();
        enabled = cfg->LogToFile.value_or_default() || cfg->LogToConsole.value_or_default() ||
                  cfg->LogToNGX.value_or_default();
        if (enabled) started = GetTickCount64();
    }
    ~NrRetirementObservation()
    {
        if (!enabled) return;
        // Evaluate owns g_nrMutex. At most one summary per second per handle;
        // no per-frame disk trace, and no timing/counter work with logging off.
        struct Window { unsigned long long started = 0; DlssNr::NrRetirementCadence stats; };
        static std::unordered_map<unsigned int, Window> windows;
        auto& window = windows[handle];
        if (window.started == 0) window.started = started;
        const auto now = GetTickCount64();
        window.stats.Observe(now - started, admitted, waited, pending);
        if (now - window.started < 1000) return;
        LOG_INFO("OFXR-BRIDGE V449 NR cadence handle {} calls {} waits {} skips {} pending {} cpu_total_ms {} cpu_max_ms {} scope=feature",
                 handle, window.stats.calls, window.stats.waits, window.stats.skipped,
                 window.stats.pending, window.stats.totalMs, window.stats.maximumMs);
        window.stats = {};
        window.started = now;
    }
};

bool PruneRetiredSubmittedFlightsLocked(NrHandleFlight& flight, bool& deviceRemoved)
{
    bool pruned = false;
    while (!flight.submitted.empty())
    {
        const auto& front = flight.submitted.front();
        if (front.fence == nullptr || front.fenceValue == 0)
        {
            flight.submitted.pop_front();
            pruned = true;
            continue;
        }
        const auto completed = front.fence->GetCompletedValue();
        if (completed == UINT64_MAX)
        {
            deviceRemoved = true;
            return pruned;
        }
        if (DlssNr::NrFenceRetired(completed, front.fenceValue))
        {
            flight.submitted.pop_front();
            pruned = true;
            continue;
        }
        break;
    }
    return pruned;
}

bool RetirePreviousNrEvaluate(unsigned int sourceHandleId)
{
    NrRetirementObservation observation(sourceHandleId);
    Microsoft::WRL::ComPtr<ID3D12Fence> fence;
    unsigned long long fenceValue = 0;
    bool deviceRemoved = false;

    {
        std::lock_guard<std::mutex> lock(g_nrFlightMutex);
        const auto found = g_nrFlights.find(sourceHandleId);
        if (found == g_nrFlights.end())
            return observation.admitted = true;

        auto& flight = found->second;
        if (flight.awaitingSubmission)
        {
            observation.pending = true;
            // A second observation can arrive while feature initialization or
            // an earlier evaluation is still being recorded. Do not wait here:
            // this thread may owe ExecuteCommandLists. Defer without poisoning
            // the session; never reuse the unsubmitted model/scratch state.
            const auto skipped = ++g_nrRetirementSkips;
            if (skipped == 1 || (skipped % 120) == 0)
                LOG_WARN("OFXR-BRIDGE V449 DLSS-NR skipped handle {}: its previous command list has not been submitted yet (skip {})",
                         sourceHandleId, skipped);
            return false;
        }

        PruneRetiredSubmittedFlightsLocked(flight, deviceRemoved);
        if (!deviceRemoved && !flight.submitted.empty())
        {
            // Feature creation recordings (mustRetire) must finish on the GPU before
            // the first evaluation uses the new vendor feature.
            const NrSubmittedFlight* target = nullptr;
            for (auto it = flight.submitted.rbegin(); it != flight.submitted.rend(); ++it)
            {
                if (it->mustRetire)
                {
                    target = &(*it);
                    break;
                }
            }
            // Normal evaluations allow up to kMaxInFlightEvaluations = 2 submitted
            // frames per handle (using pooled NGX parameters and the codec constant ring).
            // Only retire the oldest in-flight evaluation once the ring is full.
            if (target == nullptr && flight.submitted.size() >= NrHandleFlight::kMaxInFlightEvaluations)
            {
                target = &flight.submitted.front();
            }
            if (target != nullptr)
            {
                fence = target->fence;
                fenceValue = target->fenceValue;
            }
        }
    }

    if (deviceRemoved)
    {
        g_runtime.failed = true;
        g_runtime.reason = "NR device was removed while retiring its previous evaluation";
        return false;
    }

    const auto completed = fence == nullptr ? 0 : fence->GetCompletedValue();
    if (NrFlightTrace::RecordingEnabled()) {
        wchar_t retirementLabel[200] {};
        swprintf_s(retirementLabel, L"NR_REUSE handle=%u fence=%p required=%llu completed=%llu",
                   sourceHandleId, fence.Get(), fenceValue, completed);
        NrFlightTrace::Write("NR_REUSE", nullptr, retirementLabel);
    }
    if (completed == UINT64_MAX) {g_runtime.failed=true;g_runtime.reason="NR device was removed while retiring its previous evaluation";return false;}
    if (fence == nullptr || fenceValue == 0 || DlssNr::NrFenceRetired(completed, fenceValue))
        return observation.admitted = true;

    // Retire the blocking flight before admitting another evaluation: bypass/resume was visibly
    // toggling NR. The 100ms limit is a safety watchdog, not an added delay. A failed watchdog
    // latches NR unavailable instead of repeatedly alternating unprocessed/processed frames.
    observation.waited = true;
    struct ReusableWaitEvent
    {
        HANDLE handle = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        ~ReusableWaitEvent() { if (handle != nullptr) CloseHandle(handle); }
    };
    thread_local ReusableWaitEvent waitEvent;
    HANDLE eventHandle = waitEvent.handle;
    if (eventHandle != nullptr)
    {
        ResetEvent(eventHandle);
        const HRESULT setResult = fence->SetEventOnCompletion(fenceValue, eventHandle);
        if (SUCCEEDED(setResult))
        {
            const DWORD waitResult = WaitForSingleObject(eventHandle, 100);
            if (waitResult == WAIT_OBJECT_0 && DlssNr::NrFenceRetired(fence->GetCompletedValue(), fenceValue))
            {
                std::lock_guard<std::mutex> lock(g_nrFlightMutex);
                const auto found = g_nrFlights.find(sourceHandleId);
                if (found != g_nrFlights.end())
                {
                    bool removedAfterWait = false;
                    PruneRetiredSubmittedFlightsLocked(found->second, removedAfterWait);
                }
                return observation.admitted = true;
            }
        }
    }

    g_runtime.failed=true;
    g_runtime.reason="NR previous GPU evaluation exceeded its 100ms safety watchdog; toggle NR to retry";
    const auto skipped = ++g_nrRetirementSkips;
    if (skipped == 1 || (skipped % 120) == 0)
        LOG_WARN("OFXR-BRIDGE V850 DLSS-NR stopped handle {}: previous GPU evaluate has not retired (stop {})",
                 sourceHandleId, skipped);
    return false;
}

// Writes matched before/after frames on request, so comparisons stop depending on video.
capture::FrameCapture g_capture;

// One capture happens on its own each session, so there is always a fresh sample without anyone having
// to remember to ask. Started after the scene has had a moment to settle: the first frames after a
// feature is built carry its reset, and are not representative of anything.
constexpr unsigned long long kAutoCaptureAfterFrames = 180;
bool g_autoCaptureDone = false;

// Cleared once per run, so a session's captures are its own and nothing accumulates across launches.
unsigned long long g_frames = 0;

// Captured readbacks follow the same exact recording as the model and scratch.
std::vector<std::shared_ptr<NrRetirementToken>> g_captureRetirements;
bool CaptureRetired()
{
    return g_capture.readyToWrite() && std::all_of(g_captureRetirements.begin(),
        g_captureRetirements.end(), TokenRetired);
}

// Dropping a file named dlssnr-capture.trigger beside OFXR requests a capture, so a session can
// be asked for one from outside the game -- no alt-tab, no menu. Checked once a second, effectively.
void CheckCaptureTrigger()
{
    if (!NrFlightTrace::Enabled()) return;
    if ((g_frames % 60) != 0)
        return;

    std::error_code ec;
    const auto trigger = Util::DllPath().remove_filename() / "dlssnr-capture.trigger";

    if (std::filesystem::exists(trigger, ec))
    {
        std::filesystem::remove(trigger, ec);
        DlssNr::RequestCapture(capture::kMaxFrames);
        LOG_INFO("DLSS-NR capture requested by trigger file");
    }
}

// The encoded mean is aimed here. Mid-grey rather than anything brighter: the model has to see both the
// shadow detail it might lift and the highlights it must not blow out.
constexpr float kTargetEncodedMean = 0.45f;

// How fast the derived value follows the scene. Readings arrive a few times a second, and an exposure
// that lunges at every cut is worse than one that arrives a moment late.
constexpr float kWhitePointBlend = 0.25f;

// Recomputes the white point from a measured mean. Inverting the encode for the white point that puts
// that mean at the target gives wp = mean * (1 - t^g) / t^g.
float WhitePointForMean(float meanLuma)
{
    const float encoded = powf(kTargetEncodedMean, 2.2f);
    const float ratio = encoded / (1.0f - encoded);
    const float wp = meanLuma / ratio;
    // A black frame between scenes would otherwise drive this to zero and divide the next frame by it.
    return wp < 0.01f ? 0.01f : (wp > 10000.0f ? 10000.0f : wp);
}

std::filesystem::path g_dllDir;

// Loads the forwarder that owns the calls into the snippet.
bool EnsureForwarder()
{
    if (g_runtime.forwarder != nullptr)
        return g_runtime.forwarderReady;

    if (g_dllDir.empty())
        g_dllDir = Util::DllPath().remove_filename();

    // Beside OFXR first, then beside the executable: someone dropping this into a game folder may
    // reasonably put it in either place.
    auto found = Util::FindFilePath(g_dllDir, "nvngx.dll_dlssnr.dll");

    if (!found.has_value())
        found = Util::FindFilePath(Util::ExePath().remove_filename(), "nvngx.dll_dlssnr.dll");

    if (!found.has_value())
    {
        LOG_ERROR("nvngx.dll_dlssnr.dll not found beside OFXR ({}) or the game executable",
                  g_dllDir.string());
        g_runtime.reason = "nvngx.dll_dlssnr.dll is missing";
        return false;
    }

    // FindFilePath hands back the file itself, not the directory holding it.
    const auto path = found.value();
    g_runtime.forwarder = LoadLibraryW(path.wstring().c_str());

    if (g_runtime.forwarder == nullptr)
    {
        LOG_ERROR("nvngx.dll_dlssnr.dll found at {} but would not load, error {}", path.string(),
                  GetLastError());
        g_runtime.reason = "nvngx.dll_dlssnr.dll would not load";
        return false;
    }

    g_runtime.create = (PFN_NrCreate) GetProcAddress(g_runtime.forwarder, "dlssnr_call_create");
    g_runtime.evaluate =
        (PFN_NrEvaluate) GetProcAddress(g_runtime.forwarder, "dlssnr_call_evaluate");
    g_runtime.release = (PFN_NrRelease) GetProcAddress(g_runtime.forwarder, "dlssnr_call_release");
    g_runtime.setExtras =
        (PFN_NrSetExtras) GetProcAddress(g_runtime.forwarder, "dlssnr_call_set_extras");
    g_runtime.setContract =
        (PFN_NrSetContract) GetProcAddress(g_runtime.forwarder, "dlssnr_call_set_contract");
    g_runtime.setFloatSlot =
        (PFN_NrSetFloatSlot) GetProcAddress(g_runtime.forwarder, "dlssnr_call_set_float_slot");
    g_runtime.probeFloat =
        (PFN_NrProbeFloat) GetProcAddress(g_runtime.forwarder, "dlssnr_call_probe_float");
    g_runtime.lastInit = (int*) GetProcAddress(g_runtime.forwarder, "dlssnr_call_last_init");
    g_runtime.lastCreate = (int*) GetProcAddress(g_runtime.forwarder, "dlssnr_call_last_create");

    const unsigned exportMask = (g_runtime.create ? 1u : 0u) |
        (g_runtime.evaluate ? 2u : 0u) | (g_runtime.release ? 4u : 0u) |
        (g_runtime.setExtras ? 8u : 0u) | (g_runtime.setContract ? 16u : 0u) |
        (g_runtime.setFloatSlot ? 32u : 0u) | (g_runtime.probeFloat ? 64u : 0u);
    std::array<wchar_t, 32768> loadedPath{};
    const auto loadedLength = GetModuleFileNameW(g_runtime.forwarder,
        loadedPath.data(), static_cast<DWORD>(loadedPath.size()));
    LOG_INFO("OFXR-BRIDGE V449 NR forwarder requested={} loaded={} exports=0x{:X} required=0x{:X}",
        path.string(), loadedLength && loadedLength < loadedPath.size()
            ? wstring_to_string(std::wstring(loadedPath.data(), loadedLength)) : "unknown",
        exportMask, nr_forwarder::required_exports);
    g_runtime.forwarderReady = nr_forwarder::complete(exportMask);
    if (!g_runtime.forwarderReady)
    {
        LOG_ERROR("OFXR-BRIDGE V449 NR forwarder ABI mismatch: missing export mask=0x{:X}; use the matched checkpoint forwarder",
            nr_forwarder::required_exports & ~exportMask);
        g_runtime.reason = "the forwarder is missing its exports";
        return false;
    }

    LOG_INFO("DLSS-NR forwarder loaded from {}", path.string());
    return true;
}

// The model needs the driver core's own capability block: it carries the snippet and preset callbacks a
// feature expects at create time, which a freshly allocated block does not have.
void DiscoverFloatSlot(NVSDK_NGX_Parameter* params);

bool EnsureHandleParams(NrModelFeature& nr, ID3D12Device* device)
{
    if (nr.params != nullptr)
        return true;

    if (!NrNgxCore::IsDx12Inited() && !NrNgxCore::InitDx12(device))
    {
        g_runtime.reason = "the NGX core would not initialise";
        return false;
    }

    if (NrNgxCore::D3D12_GetCapabilityParameters() == nullptr ||
        NrNgxCore::D3D12_DestroyParameters() == nullptr)
    {
        g_runtime.reason = "the NGX core cannot own per-handle capability parameters";
        return false;
    }

    if (NrNgxCore::D3D12_GetCapabilityParameters()(&nr.params) != NVSDK_NGX_Result_Success ||
        nr.params == nullptr)
    {
        nr.params = nullptr;
        g_runtime.reason = "the NGX core refused its capability parameters";
        return false;
    }

    // Before anything is written to it, work out where this block keeps floats.
    DiscoverFloatSlot(nr.params);
    if (g_capabilityFloatSlot < 0)
    {
        NrNgxCore::D3D12_DestroyParameters()(nr.params);
        nr.params = nullptr;
        g_runtime.reason = "cannot safely write the per-handle NR float parameters";
        return false;
    }
    return true;
}

NVSDK_NGX_Parameter* EvaluateParamsForCommandList(
    NrModelFeature& nr,
    ID3D12GraphicsCommandList* commandList,
    ID3D12Device* device)
{
    if (commandList == nullptr || device == nullptr)
        return nullptr;

    const auto currentToken = CurrentRetirement();
    if (currentToken != nullptr)
    {
        for (auto& slot : nr.evaluateParams)
        {
            if (slot.params == nullptr) continue;
            if (slot.retirement == currentToken)
                return slot.params;
            if (TokenRetired(slot.retirement))
            {
                slot.lastList = commandList;
                slot.retirement = currentToken;
                return slot.params;
            }
        }
    }
    else
    {
        for (auto& slot : nr.evaluateParams)
        {
            if (slot.params != nullptr && slot.lastList == commandList)
                return slot.params;
        }
    }

    if (!NrNgxCore::IsDx12Inited() && !NrNgxCore::InitDx12(device))
    {
        g_runtime.reason = "the NGX core would not initialise";
        return nullptr;
    }

    if (NrNgxCore::D3D12_GetCapabilityParameters() == nullptr ||
        NrNgxCore::D3D12_DestroyParameters() == nullptr)
    {
        g_runtime.reason = "the NGX core cannot own per-command-list evaluate parameters";
        return nullptr;
    }

    NVSDK_NGX_Parameter* params = nullptr;
    if (NrNgxCore::D3D12_GetCapabilityParameters()(&params) != NVSDK_NGX_Result_Success ||
        params == nullptr)
    {
        g_runtime.reason = "the NGX core refused its per-command-list evaluate parameters";
        return nullptr;
    }

    DiscoverFloatSlot(params);
    if (g_capabilityFloatSlot < 0)
    {
        NrNgxCore::D3D12_DestroyParameters()(params);
        g_runtime.reason = "cannot safely write the per-command-list NR float parameters";
        return nullptr;
    }

    nr.evaluateParams.push_back({ params, commandList, currentToken });
    LOG_INFO("OFXR-BRIDGE V449 DLSS-NR acquired params {:X} for command list {:X} (pool {})",
             (size_t) params, (size_t) commandList, nr.evaluateParams.size());
    return params;
}

// Works out which vtable slot this parameter block keeps floats in, by writing a known value through
// each candidate and asking for it back through the header's typed getter. Only a slot that returns the
// value it was given is accepted.
//
// Slot 1 is where the public header declares the float overload, so it is tried first and wins wherever
// that assumption holds. It does not hold for the driver's own block: every float written there reads
// back as FAIL_UnsupportedParameter while every uint lands, which is why intensity, local structure,
// local tone and skin structure never did anything.
void DiscoverFloatSlot(NVSDK_NGX_Parameter* params)
{
    if (g_runtime.floatSlotKnown || params == nullptr || g_runtime.probeFloat == nullptr ||
        g_runtime.setFloatSlot == nullptr)
        return;

    g_runtime.floatSlotKnown = true;

    static const char* kProbeKey = "DLSSNR.OptiScalerFloatProbe";
    static const int kCandidates[] = { 1, 2, 5, 6, 7, 4, 3, 0 };
    const float expected = 0.375f; // exact in binary, so the round trip is exact or it is wrong

    for (int slot : kCandidates)
    {
        float readBack = 0.0f;
        g_runtime.probeFloat(params, kProbeKey, expected, slot);

        if (params->Get(kProbeKey, &readBack) == NVSDK_NGX_Result_Success && readBack == expected)
        {
            g_runtime.setFloatSlot(slot);
            g_capabilityFloatSlot = slot;
            LOG_INFO("DLSS-NR float parameters go through vtable slot {}", slot);
            return;
        }
    }

    LOG_ERROR("DLSS-NR could not find the float setter: intensity, local structure, local tone and skin "
              "structure will have no effect. The uint parameters still apply.");
}

// Switching inject points changes the surface format underneath the scratch set: the finished frame
// works in the swapchain's format, the pre-frame-generation path in the upscaler's. A stale set either
// clamps linear HDR into an 8-bit texture -- wrong brightness until something forces a rebuild -- or
// hands CopyResource mismatched formats, which fails silently and makes the whole pass appear to do
// nothing. So the set is torn down whenever the format it was built for is not the format needed now.
// Retired features, parameters and surfaces retain their exact recording token.
// Only completion of that recording's real queue fence releases them.
struct NrRetired
{
    void* feature = nullptr;
    std::shared_ptr<NrHost::Host> host;
    ID3D12Resource* resource = nullptr;
    NVSDK_NGX_Parameter* params = nullptr;
    std::shared_ptr<NrRetirementToken> retirement;
    std::shared_ptr<DlssNr_Dx12> compose;
};

std::vector<NrRetired> g_nrRetired;

void ParkNrFeature(void*& feature)
{
    if (feature == nullptr)
        return;

    NrRetired r;
    r.feature = feature;
    r.retirement = CurrentRetirement();
    feature = nullptr;
    g_nrRetired.push_back(std::move(r));
}

void ParkNrHost(std::shared_ptr<NrHost::Host>& host)
{
    if (!host)
        return;

    NrRetired r;
    r.host = std::move(host);
    r.retirement = CurrentRetirement();
    g_nrRetired.push_back(std::move(r));
}

void ParkNrResource(ID3D12Resource*& res)
{
    if (res == nullptr)
        return;

    NrRetired r;
    r.resource = res;
    r.retirement = CurrentRetirement();
    res = nullptr;
    g_nrRetired.push_back(r);
}

void ParkNrParams(NVSDK_NGX_Parameter*& params)
{
    if (params == nullptr)
        return;

    NrRetired r;
    r.params = params;
    r.retirement = CurrentRetirement();
    params = nullptr;
    g_nrRetired.push_back(r);
}

void ParkNrEvaluateParams(NrModelFeature& nr)
{
    for (auto& slot : nr.evaluateParams)
    {
        if (slot.params == nullptr) continue;
        NrRetired r;
        r.params = slot.params;
        r.retirement = slot.retirement ? std::move(slot.retirement) : CurrentRetirement();
        slot.params = nullptr;
        g_nrRetired.push_back(std::move(r));
    }
    nr.evaluateParams.clear();
}

void ParkNrCodec(std::shared_ptr<DlssNr_Dx12>& compose);
void ParkSecondPass(NrPerHandle& nr)
{
    const bool hadSecond = nr.second != nullptr || nr.secondClamp != nullptr;
    if (nr.second) {
        ParkNrFeature(nr.second->feature);
        ParkNrHost(nr.second->host);
        ParkNrParams(nr.second->params);
        ParkNrEvaluateParams(*nr.second);
        ParkNrResource(nr.second->output);
        nr.second.reset();
    }
    ParkNrResource(nr.secondClamp);
    // Immutable codec bindings retain their referenced textures. Retire the
    // codec with the same exact token too, including when NR is switched off
    // and no subsequent recording would otherwise prune those bindings.
    if (hadSecond) ParkNrCodec(nr.compose);
    nr.secondFailed = nr.secondSucceeded = false;
    nr.secondReason.clear();
}

void ParkNrCodec(std::shared_ptr<DlssNr_Dx12>& compose)
{
    if(!compose)return;NrRetired retired;retired.compose=std::move(compose);
    retired.retirement=CurrentRetirement();g_nrRetired.push_back(std::move(retired));
}

void BindNrDevice(NrPerHandle& nr,ID3D12Device* device)
{
    if(nr.device.Get()==device) {
        // F9 may be enabled after this feature/device was first bound.
        if(NrFlightTrace::RecordingEnabled() && !nr.removalMonitor)
            nr.removalMonitor=DeviceRemovalDred::Monitor::Observe(device,Util::DllPath().parent_path());
        return;
    }
    // The caller already admitted exact prior-submission retirement. A native
    // D3D11/Vulkan handle can survive a recreated OpenXR D3D12 transport owner.
    ParkSecondPass(nr);
    ResetPostTonemapQueue(nr);
    ParkNrFeature(nr.feature);ParkNrHost(nr.host);ParkNrParams(nr.params);ParkNrEvaluateParams(nr);ParkNrCodec(nr.compose);
    for(ID3D12Resource** resource:{&nr.output,&nr.colorCopy,&nr.hdrCopy,&nr.colorSmall,
        &nr.resolveCopy,&nr.depthClone,&nr.motionClone,&nr.colorRegion,&nr.foveaFeatherCopy,&nr.depthSmall,&nr.motionSmall,&nr.prevColor,&nr.flowCoarse,&nr.exposure})ParkNrResource(*resource);
    const bool source_reset=nr.sourceReset;nr={};nr.device=device;nr.sourceReset=source_reset;
    if(NrFlightTrace::RecordingEnabled())
        nr.removalMonitor=DeviceRemovalDred::Monitor::Observe(device,Util::DllPath().parent_path());
}

struct NrCodecRecording
{
    std::shared_ptr<DlssNr_Dx12> codec;
    explicit NrCodecRecording(std::shared_ptr<DlssNr_Dx12> value):codec(std::move(value)){codec->begin_recording();}
    ~NrCodecRecording(){codec->end_recording();}
};

void TickNrRetired()
{
    for (size_t i = 0; i < g_nrRetired.size();)
    {
        if (!TokenRetired(g_nrRetired[i].retirement))
        {
            ++i;
            continue;
        }

        if (g_nrRetired[i].feature != nullptr && g_runtime.release != nullptr)
            g_runtime.release(g_nrRetired[i].feature);

        if (g_nrRetired[i].resource != nullptr)
            g_nrRetired[i].resource->Release();

        if (g_nrRetired[i].params != nullptr &&
            NrNgxCore::D3D12_DestroyParameters() != nullptr)
            NrNgxCore::D3D12_DestroyParameters()(g_nrRetired[i].params);

        g_nrRetired.erase(g_nrRetired.begin() + i);
    }
}

void ReleaseSurfacesIfFormatChanged(NrPerHandle& nr, DXGI_FORMAT needed)
{
    if (nr.output == nullptr || nr.output->GetDesc().Format == needed)
        return;

    LOG_INFO("DLSS-NR rebuilding surfaces: format {} -> {} (inject point changed)",
             (int) nr.output->GetDesc().Format, (int) needed);

    ParkNrFeature(nr.feature);
    ParkNrHost(nr.host);
    ParkNrParams(nr.params);
    ParkNrEvaluateParams(nr);

    ParkSecondPass(nr);

    for (ID3D12Resource** r :
         { &nr.output, &nr.colorCopy, &nr.colorRegion, &nr.hdrCopy, &nr.colorSmall, &nr.exposure, &nr.depthSmall, &nr.motionSmall, &nr.prevColor, &nr.flowCoarse, &nr.resolveCopy, &nr.foveaFeatherCopy })
        ParkNrResource(*r);

    nr.exposureInitialized=false;
    nr.prevColorValid=false;
    nr.reset = true;
}

ID3D12Resource* CreateScratch(ID3D12Device* device, DXGI_FORMAT format, unsigned int width,
                              unsigned int height)
{
    D3D12_HEAP_PROPERTIES heap {};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC desc {};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = width;
    desc.Height = height;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    // The model writes its result, so the destination has to be a UAV.
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;

    ID3D12Resource* res = nullptr;
    device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&res));
    return res;
}

void Barrier(ID3D12GraphicsCommandList* cmdList, ID3D12Resource* res, D3D12_RESOURCE_STATES from,
             D3D12_RESOURCE_STATES to, const wchar_t* role,
             UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES)
{
    if (from == to)
        return;

    D3D12_RESOURCE_BARRIER b {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = res;
    b.Transition.Subresource = subresource;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
    DredMarkers::BeforeBarrier(cmdList, role, res, from, to);
    cmdList->ResourceBarrier(1, &b);
    NrFlightTrace::BarrierAfter(cmdList, role, res, from, to);
}

ID3D12Resource* PrivateNrGuide(ID3D12Device* device, ID3D12GraphicsCommandList* cmdList,
                             ID3D12Resource* source, ID3D12Resource** snapshot, bool& reset)
{
    const HRESULT result = DlssNr::SnapshotNrGuide(device, cmdList, source, snapshot, Barrier,
        [&](ID3D12Resource*& replaced) { ParkNrResource(replaced); reset = true; });
    if (FAILED(result)) {
        NrFlightTrace::Write("NR_GUIDE_FAILED", cmdList, L"OFXR-BRIDGE V449 private NR guide", source,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE, result);
        return nullptr;
    }
    NrFlightTrace::Write("NR_GUIDE_PRIVATE", cmdList, L"OFXR-BRIDGE V449 private NR guide", *snapshot);
    return *snapshot;
}

// The upscaler's own names differ between super resolution and ray reconstruction, and only one set is
// present on any given block.
// Whether a surface can physically hold linear HDR.
//
// Only a float format can: linear light is open-ended and runs far past 1.0, which a normalised
// integer surface cannot represent. An 8-bit UNORM frame is finished, display-referred output, and
// so is a 10-bit one -- HDR10 is PQ-encoded, which is display-referred too.
//
// The game's IsHDR flag is a statement of intent that is not always true, and believing it over a
// format that cannot hold linear light means encoding an already-encoded frame a second time.
// Lifetime remains per native handle, under the existing exact submission
// retirement. Restore our small guides on every exit; never alter game guides.
struct MatchedNrGuides {
 ID3D12GraphicsCommandList* list{};ID3D12Resource* depth{},*motion{};
 ~MatchedNrGuides(){if(depth) {
  Barrier(list,depth,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,L"NR small depth reusable");
  Barrier(list,motion,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,L"NR small motion reusable");
 }}
};
struct NrFoveatedCropPlan {
    bool active{};
    unsigned int x{};
    unsigned int y{};
    unsigned int w{};
    unsigned int h{};
    float featherU{0.10f};
    float featherV{0.10f};
    bool elliptical{true};
};

int ResolveNrHandleEye(
    NrPerHandle& nr,
    unsigned int sourceHandleId,
    unsigned int fullW,
    unsigned int fullH,
    const DlssNr::NrFoveatedSubrectEyeInputs& eyeInputs,
    int explicitEye) noexcept {
    const int directEye = DlssNr::ResolveNrFoveatedEye(
        eyeInputs, explicitEye, xrfg::foveated::lookup_stream_eye(sourceHandleId), -1);
    if (directEye == 0 || directEye == 1) {
        nr.foveaAutoEye = directEye;
        nr.foveaAutoW = fullW;
        nr.foveaAutoH = fullH;
        return directEye;
    }
    if ((nr.foveaAutoEye == 0 || nr.foveaAutoEye == 1) &&
        nr.foveaAutoW == fullW && nr.foveaAutoH == fullH) {
        return nr.foveaAutoEye;
    }
    std::vector<DlssNr::NrAutoEyeSlotEntry> entries;
    entries.reserve(g_nrByHandle.size());
    for (const auto& [otherId, otherNr] : g_nrByHandle) {
        if (otherId == sourceHandleId || DlssNr::IsPostTonemapHandleId(otherId)) continue;
        const int otherEye = (otherNr.foveaLastEye == 0 || otherNr.foveaLastEye == 1)
            ? otherNr.foveaLastEye : otherNr.foveaAutoEye;
        if (otherEye != 0 && otherEye != 1) continue;
        entries.push_back({otherId, otherEye, otherNr.foveaAutoW, otherNr.foveaAutoH});
    }
    const int chosen = DlssNr::PickNrAutoEyeSlot(entries, sourceHandleId, fullW, fullH, g_nrNextAutoEye);
    nr.foveaAutoEye = chosen;
    nr.foveaAutoW = fullW;
    nr.foveaAutoH = fullH;
    return chosen;
}

NrFoveatedCropPlan ComputeNrFoveatedCrop(
    NrPerHandle& nr,
    const NrConfiguration& cfg,
    unsigned int fullW,
    unsigned int fullH,
    unsigned int sourceHandleId,
    int explicitEye = -1) noexcept {
    NrFoveatedCropPlan plan{};
    if (!cfg.DlssNrFoveated.value_or_default() ||
        fullW < 512u || fullH < 512u || fullW >= fullH * 2u) {
        nr.foveaLockedValid = {false, false};
        nr.foveaLastEye = -1;
        return plan;
    }

    int eye = explicitEye;
    if (eye != 0 && eye != 1) {
        const int mapped = xrfg::foveated::lookup_stream_eye(sourceHandleId);
        eye = (mapped == 1) ? 1 : 0;
    }
    const bool swapEyes = cfg.DlssNrFoveatedSwapEyes.value_or_default();
    if (nr.foveaLastEye != eye || nr.foveaLastSwap != swapEyes) {
        if (nr.foveaLastEye != -1) nr.reset = true;
        if (nr.foveaLastSwap != swapEyes) nr.foveaLockedValid = {false, false};
        nr.foveaLastEye = eye;
        nr.foveaLastSwap = swapEyes;
    }

    float disp[4]{};
    float feather[2]{};
    bool elliptical = cfg.DlssNrFoveatedElliptical.value_or_default();
    if (!xrfg::foveated::query_eye_region_if_loaded(eye, disp, feather, &elliptical)) {
        const float bw = std::clamp(cfg.DlssNrFoveatedWidth.value_or_default(), 0.20f, 0.90f);
        const float bh = std::clamp(cfg.DlssNrFoveatedHeight.value_or_default(), 0.20f, 0.90f);
        const float rawOx = std::clamp(cfg.DlssNrFoveatedOffsetX.value_or_default(), -0.25f, 0.25f);
        const int fallbackEye = swapEyes ? (eye ^ 1) : eye;
        const float ox = (fallbackEye == 1) ? -rawOx : rawOx;
        const float oy = std::clamp(cfg.DlssNrFoveatedOffsetY.value_or_default(), -0.25f, 0.25f);
        const float cu = std::clamp(0.5f + ox, bw * 0.5f, 1.0f - bw * 0.5f);
        const float cv = std::clamp(0.5f + oy, bh * 0.5f, 1.0f - bh * 0.5f);
        disp[0] = std::max(0.0f, cu - bw * 0.5f);
        disp[1] = std::max(0.0f, cv - bh * 0.5f);
        disp[2] = std::min(1.0f, cu + bw * 0.5f);
        disp[3] = std::min(1.0f, cv + bh * 0.5f);
        const float tr = std::clamp(cfg.DlssNrFoveatedTransition.value_or_default(), 0.02f, 0.25f);
        feather[0] = tr * (disp[2] - disp[0]);
        feather[1] = tr * (disp[3] - disp[1]);
    }

    const float spanU = std::clamp(disp[2] - disp[0], 0.20f, 1.0f);
    const float spanV = std::clamp(disp[3] - disp[1], 0.20f, 1.0f);
    unsigned int cw = static_cast<unsigned int>(std::lround(spanU * static_cast<float>(fullW)));
    unsigned int ch = static_cast<unsigned int>(std::lround(spanV * static_cast<float>(fullH)));
    cw = std::clamp((cw + 8u) & ~15u, 256u, fullW);
    ch = std::clamp((ch + 8u) & ~15u, 256u, fullH);
    if (cw >= (fullW * 9u) / 10u && ch >= (fullH * 9u) / 10u) {
        nr.foveaLockedValid = {false, false};
        nr.foveaLastEye = -1;
        return plan;
    }

    unsigned int cx = static_cast<unsigned int>(std::lround(disp[0] * static_cast<float>(fullW)));
    unsigned int cy = static_cast<unsigned int>(std::lround(disp[1] * static_cast<float>(fullH)));
    cx = (cx + 8u) & ~15u;
    cy = (cy + 8u) & ~15u;
    if (cx + cw > fullW) cx = fullW - cw;
    if (cy + ch > fullH) cy = fullH - ch;

    // 64 px hysteresis deadzone (tracked per physical eye so single-handle AFR
    // keeps independent Left/Right locks) preserves NR temporal history during
    // eye-tracker micro-jitter while following genuine gaze saccades.
    const std::size_t eyeSlot = static_cast<std::size_t>(eye & 1);
    if (nr.foveaLockedValid[eyeSlot] &&
        nr.foveaLockedX[eyeSlot] + cw <= fullW && nr.foveaLockedY[eyeSlot] + ch <= fullH) {
        const unsigned int dx = (cx > nr.foveaLockedX[eyeSlot]) ? (cx - nr.foveaLockedX[eyeSlot]) : (nr.foveaLockedX[eyeSlot] - cx);
        const unsigned int dy = (cy > nr.foveaLockedY[eyeSlot]) ? (cy - nr.foveaLockedY[eyeSlot]) : (nr.foveaLockedY[eyeSlot] - cy);
        if (dx < 64u && dy < 64u) {
            cx = nr.foveaLockedX[eyeSlot];
            cy = nr.foveaLockedY[eyeSlot];
        } else {
            nr.foveaLockedX[eyeSlot] = cx;
            nr.foveaLockedY[eyeSlot] = cy;
        }
    } else {
        nr.foveaLockedX[eyeSlot] = cx;
        nr.foveaLockedY[eyeSlot] = cy;
        nr.foveaLockedValid[eyeSlot] = true;
    }

    plan.active = true;
    plan.x = cx;
    plan.y = cy;
    plan.w = cw;
    plan.h = ch;
    plan.featherU = std::clamp(feather[0] / std::max(spanU, 0.05f), 0.04f, 0.40f);
    plan.featherV = std::clamp(feather[1] / std::max(spanV, 0.05f), 0.04f, 0.40f);
    plan.elliptical = elliptical;
    return plan;
}

void ApplyNrCompareParams(
    DlssNrConstants& resolveParams,
    const NrConfiguration& cfg,
    int eyeIndex,
    const NrFoveatedCropPlan& fovea,
    unsigned int fullW) noexcept {
    const uint32_t cmpMode = cfg.DlssNrCompare.value_or_default();
    if (cmpMode == 0u) {
        resolveParams.CompareMode = 0u;
        resolveParams.CompareSplit = cfg.DlssNrCompareSplit.value_or_default();
    } else {
        float optUv[2]{0.5f, 0.5f};
        const bool hasOpt = (eyeIndex == 0 || eyeIndex == 1) &&
            xrfg::foveated::query_eye_optical_center_if_loaded(eyeIndex, optUv);
        resolveParams.CompareMode = 2u;
        resolveParams.CompareSplit = DlssNr::ComputeNrCompareSplit(
            cmpMode,
            cfg.DlssNrCompareSplit.value_or_default(),
            optUv[0],
            hasOpt,
            fovea.active,
            fovea.x,
            fovea.w,
            fullW);
    }
    resolveParams.CompareZoom = std::max(1.0f, cfg.DlssNrCompareZoom.value_or_default());
    resolveParams.CompareSwap = cfg.DlssNrCompareSwap.value_or_default() ? 1u : 0u;
}

 bool MatchPrivateNrGuides(NrPerHandle& nr,ID3D12Device* device,ID3D12GraphicsCommandList* list,
 const NVSDK_NGX_Parameter* params,unsigned renderWidth,unsigned renderHeight,
 unsigned outputWidth,unsigned outputHeight,unsigned workWidth,unsigned workHeight,unsigned flags,
 bool reduced,ID3D12Resource*& depth,ID3D12Resource*& motion,unsigned& suppliedWidth,unsigned& suppliedHeight,
 float& scaleX,float& scaleY,MatchedNrGuides& restore,
 const DlssNr::GuideRegion* overrideDepth=nullptr,const DlssNr::GuideRegion* overrideMotion=nullptr,
 bool requireTightMotion=false) {
 const auto get=[&](const char* name){unsigned v{};params->Get(name,&v);return v;};
 const bool low=(flags&NVSDK_NGX_DLSS_Feature_Flags_MVLowRes)!=0;
 const unsigned referenceW=overrideMotion ? overrideMotion->width : (low?renderWidth:outputWidth);
 const unsigned referenceH=overrideMotion ? overrideMotion->height : (low?renderHeight:outputHeight);
 const DlssNr::GuideRegion d=overrideDepth ? *overrideDepth
     : DlssNr::GuideRegion{get(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X),get(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y),renderWidth,renderHeight};
 const DlssNr::GuideRegion m=overrideMotion ? *overrideMotion
     : DlssNr::GuideRegion{get(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X),get(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y),referenceW,referenceH};
 const auto dd=depth->GetDesc(),md=motion->GetDesc();
 if(!DlssNr::GuideFits(d,dd.Width,dd.Height)||!DlssNr::GuideFits(m,md.Width,md.Height))return false;
 suppliedWidth=m.width;suppliedHeight=m.height;
 const bool motionPadded = requireTightMotion && (md.Width != m.width || md.Height != m.height);
 if(reduced || overrideDepth || overrideMotion || d.x || d.y || m.x || m.y || motionPadded) {
  const DXGI_FORMAT motion_small_format =
      (md.Format == DXGI_FORMAT_R16G16_FLOAT || md.Format == DXGI_FORMAT_R16G16_TYPELESS ||
       md.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || md.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS)
          ? DXGI_FORMAT_R16G16_FLOAT
          : DXGI_FORMAT_R32G32_FLOAT;
  if(nr.depthSmall) {
   const auto desc=nr.depthSmall->GetDesc();
   if(desc.Width!=workWidth||desc.Height!=workHeight)ParkNrResource(nr.depthSmall);
  }
  if(nr.motionSmall) {
   const auto desc=nr.motionSmall->GetDesc();
   if(desc.Width!=workWidth||desc.Height!=workHeight||desc.Format!=motion_small_format)ParkNrResource(nr.motionSmall);
  }
  if(!nr.depthSmall)nr.depthSmall=CreateScratch(device,DXGI_FORMAT_R32_FLOAT,workWidth,workHeight);
  if(!nr.motionSmall)nr.motionSmall=CreateScratch(device,motion_small_format,workWidth,workHeight);
  if(!nr.depthSmall||!nr.motionSmall)return false;
  DlssNrConstants c{};c.Mode=DlssNrMode_ResizePrivateGuides;c.Width=workWidth;c.Height=workHeight;
  c.DepthX=d.x;c.DepthY=d.y;c.DepthWidth=d.width;c.DepthHeight=d.height;
  c.MotionX=m.x;c.MotionY=m.y;c.MotionWidth=m.width;c.MotionHeight=m.height;
  if(!nr.compose->Dispatch(list,c,depth,motion,nullptr,nullptr,nullptr,nr.depthSmall,nr.motionSmall))return false;
  depth=nr.depthSmall;motion=nr.motionSmall;
  Barrier(list,depth,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,L"NR small depth ready");
  Barrier(list,motion,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,L"NR small motion ready");
  restore.list=list;restore.depth=depth;restore.motion=motion;
  suppliedWidth=workWidth;suppliedHeight=workHeight;
 }
 scaleX=DlssNr::GuideScale(nr.guideMvScaleX,suppliedWidth,referenceW);
 scaleY=DlssNr::GuideScale(nr.guideMvScaleY,suppliedHeight,referenceH);
 return true;
}

bool FormatCanHoldLinearHdr(DXGI_FORMAT format)
{
    switch (format)
    {
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R11G11B10_FLOAT:
        return true;
    default:
        return false;
    }
}

ID3D12Resource* GetResource(const NVSDK_NGX_Parameter* params, const char* a, const char* b)
{
    ID3D12Resource* res = nullptr;

    if (params->Get(a, &res) == NVSDK_NGX_Result_Success && res != nullptr)
        return res;

    res = nullptr;

    if (params->Get(b, &res) == NVSDK_NGX_Result_Success && res != nullptr)
        return res;

    // The same key again, as a plain pointer.
    //
    // NVSDK_NGX_Parameter has a typed setter per resource kind and an untyped one, and on a real NGX
    // parameter block those are separate slots: what goes in through Set(name, void*) does not come
    // back out of Get(name, ID3D12Resource**). A game running its own D3D12 upscaler sets these
    // typed, so the typed read above is enough and always was.
    //
    // OFXR-BRIDGE D3D11/Vulkan ingress exposes immutable D3D12 transport
    // resources. Retain the native NGX untyped-slot convention as well as the
    // typed read, since those are separate slots in real NGX parameter blocks.
    void* untyped = nullptr;

    if (params->Get(a, &untyped) == NVSDK_NGX_Result_Success && untyped != nullptr)
        return static_cast<ID3D12Resource*>(untyped);

    untyped = nullptr;

    if (params->Get(b, &untyped) == NVSDK_NGX_Result_Success && untyped != nullptr)
        return static_cast<ID3D12Resource*>(untyped);

    return nullptr;
}

// A change has to hold still before it is acted on: a slider being dragged reports a new value every
// frame, and each one would otherwise mean a new model.
constexpr unsigned long long kSettleFrames = 30;

// The extras the official integration sets: global tone (read at create) and the interface inputs.
// Written before every create and evaluate, nulls included, so nothing stale ever sits in the block.
void SetExtras(NVSDK_NGX_Parameter* params, const NrConfiguration& cfg, ID3D12Resource* ui,
               ID3D12Resource* backbuffer, unsigned int uiWidth, unsigned int uiHeight,
               unsigned int bbWidth, unsigned int bbHeight, float globalToneOverride = -1.0f)
{
    if (g_runtime.setExtras == nullptr || params == nullptr)
        return;

    const float globalTone = globalToneOverride >= 0.0f
        ? globalToneOverride
        : cfg.DlssNrGlobalTone.value_or_default();
    g_runtime.setExtras(params, globalTone, ui, ui, backbuffer, uiWidth, uiHeight, bbWidth, bbHeight);
}

struct NrPassTuning {
    unsigned int preset = 0;
    float intensity = 1.0f;
    unsigned int style = 0;
    float localStructure = 1.0f;
    float localTone = 1.0f;
    float globalTone = 1.0f;
    float skinStructure = -1.0f;
    bool autoMask = true;
};

NrPassTuning DesiredPassTuning(const NrConfiguration& cfg, bool isSecondPass)
{
    NrPassTuning t{};
    if (isSecondPass && cfg.DlssNrSecondPassCustom.value_or_default()) {
        t.preset = cfg.DlssNrPass2Preset.value_or_default();
        t.intensity = cfg.DlssNrPass2Intensity.value_or_default();
        t.style = cfg.DlssNrPass2Style.value_or_default();
        t.localStructure = cfg.DlssNrPass2LocalStructure.value_or_default();
        t.localTone = cfg.DlssNrPass2LocalTone.value_or_default();
    } else {
        t.preset = cfg.DlssNrPreset.value_or_default();
        t.intensity = cfg.DlssNrIntensity.value_or_default();
        t.style = cfg.DlssNrStyle.value_or_default();
        t.localStructure = cfg.DlssNrLocalStructure.value_or_default();
        t.localTone = cfg.DlssNrLocalTone.value_or_default();
    }
    t.globalTone = cfg.DlssNrGlobalTone.value_or_default();
    t.skinStructure = cfg.DlssNrSkinStructure.value_or_default();
    t.autoMask = cfg.DlssNrAutoMask.value_or_default();
    return t;
}

bool TuningMatchesFeature(const NrModelFeature& nr, const NrConfiguration& cfg, bool isSecondPass = false)
{
    const auto t = DesiredPassTuning(cfg, isSecondPass);
    return nr.builtPreset == t.preset &&
           nr.builtIntensity == t.intensity &&
           nr.builtStyle == t.style &&
           nr.builtLocalStructure == t.localStructure &&
           nr.builtLocalTone == t.localTone &&
           nr.builtGlobalTone == t.globalTone &&
           nr.builtSkinStructure == t.skinStructure &&
           nr.builtAutoMask == t.autoMask;
}

bool AnyPassNeedsNgx(const NrConfiguration& cfg)
{
    if (!xrfg::neural_hosted::is_hosted_preset(cfg.DlssNrPreset.value_or_default()))
        return true;
    if (cfg.DlssNrSecondPass.value_or_default() &&
        cfg.DlssNrSecondPassCustom.value_or_default() &&
        !xrfg::neural_hosted::is_hosted_preset(cfg.DlssNrPass2Preset.value_or_default()))
        return true;
    return false;
}

bool CreateHostedFeature(NrModelFeature& target, ID3D12Device* device,
                         unsigned int workWidth, unsigned int workHeight,
                         unsigned int preset, std::string& outError)
{
    static std::once_flag logInit;
    std::call_once(logInit, []() {
        NrHost::SetLog([](const char* line) {
            if (line && *line) LOG_INFO("{}", line);
        });
    });
    if (g_dllDir.empty())
        g_dllDir = Util::DllPath().remove_filename();
    const auto exeDir = Util::ExePath().remove_filename();
    const auto assetsRoot = xrfg::neural_hosted::find_assets_root_for_preset(preset, g_dllDir, exeDir);
    if (!assetsRoot) {
        outError = std::string(xrfg::neural_hosted::preset_name(preset)) +
            " files not found in %LOCALAPPDATA%\\ofxr-bridge\\nvfp4, OFXR\\ofxr\\nvfp4, or the game folder";
        return false;
    }
    const unsigned set = xrfg::neural_hosted::hosted_set_number(preset);
    try {
        auto options = xrfg::neural_hosted::is_hosted_fp8(preset)
            ? NrHost::Fp8Options(*assetsRoot / L"fp8")
            : NrHost::Int8Options(*assetsRoot / L"int8");
        options.callerTracksGpuLifetime = true;
        auto created = NrHost::Host::Create(device, options, workWidth, workHeight, set);
        target.host = std::shared_ptr<NrHost::Host>(std::move(created));
        g_hostedDevices.insert(device);
        return true;
    } catch (const std::exception& e) {
        outError = e.what();
        return false;
    } catch (...) {
        outError = "unknown error creating hosted Neural Rendering model";
        return false;
    }
}

// Returns true when tuning differs from the built feature AND has settled
// (or changed on a discrete button like Preset/Style/AutoMask, which rebuilds immediately).
bool ShouldRebuildForTuning(NrModelFeature& nr, const NrConfiguration& cfg, bool isSecondPass = false)
{
    const auto t = DesiredPassTuning(cfg, isSecondPass);
    if (nr.host != nullptr) {
        if (nr.builtPreset != t.preset) {
            nr.pendingTuningValid = false;
            return true;
        }
        // Hosted FP8/INT8 passes read style/intensity/structure/tone/skin/automask dynamically per frame.
        nr.builtIntensity = t.intensity;
        nr.builtStyle = t.style;
        nr.builtLocalStructure = t.localStructure;
        nr.builtLocalTone = t.localTone;
        nr.builtGlobalTone = t.globalTone;
        nr.builtSkinStructure = t.skinStructure;
        nr.builtAutoMask = t.autoMask;
        nr.pendingTuningValid = false;
        return false;
    }
    if (TuningMatchesFeature(nr, cfg, isSecondPass)) {
        nr.pendingTuningValid = false;
        return false;
    }
    const bool discreteChanged =
        nr.builtPreset != t.preset ||
        nr.builtStyle != t.style ||
        nr.builtAutoMask != t.autoMask;
    if (discreteChanged) {
        nr.pendingTuningValid = false;
        return true;
    }
    if (!nr.pendingTuningValid ||
        nr.pendingPreset != t.preset ||
        nr.pendingIntensity != t.intensity ||
        nr.pendingStyle != t.style ||
        nr.pendingLocalStructure != t.localStructure ||
        nr.pendingLocalTone != t.localTone ||
        nr.pendingGlobalTone != t.globalTone ||
        nr.pendingSkinStructure != t.skinStructure ||
        nr.pendingAutoMask != t.autoMask) {
        nr.pendingTuningValid = true;
        nr.pendingPreset = t.preset;
        nr.pendingIntensity = t.intensity;
        nr.pendingStyle = t.style;
        nr.pendingLocalStructure = t.localStructure;
        nr.pendingLocalTone = t.localTone;
        nr.pendingGlobalTone = t.globalTone;
        nr.pendingSkinStructure = t.skinStructure;
        nr.pendingAutoMask = t.autoMask;
        nr.pendingSinceFrame = g_frames;
        return false;
    }
    if (g_frames >= nr.pendingSinceFrame && (g_frames - nr.pendingSinceFrame) >= kSettleFrames) {
        nr.pendingTuningValid = false;
        return true;
    }
    return false;
}

void RecordBuiltTuning(NrModelFeature& nr, const NrConfiguration& cfg, bool isSecondPass = false)
{
    const auto t = DesiredPassTuning(cfg, isSecondPass);
    nr.builtPreset = t.preset;
    nr.builtIntensity = t.intensity;
    nr.builtStyle = t.style;
    nr.builtLocalStructure = t.localStructure;
    nr.builtLocalTone = t.localTone;
    nr.builtGlobalTone = t.globalTone;
    nr.builtSkinStructure = t.skinStructure;
    nr.builtAutoMask = t.autoMask;
    nr.pendingTuningValid = false;
}

void LogCreatePresetReadback(NVSDK_NGX_Parameter* createParams, unsigned int wrotePreset)
{
    if (!createParams) return;
    unsigned int preset = 0;
    const NVSDK_NGX_Result r = createParams->Get("DLSSNR.Hint.Render.Preset", &preset);
    LOG_INFO("DLSS-NR create readback DLSSNR.Hint.Render.Preset -> {} (we wrote {}, result 0x{:X})",
             preset, wrotePreset, (uint32_t) r);
}

bool FailSecondPass(NrPerHandle& nr, std::string reason)
{
    nr.secondFailed = true;
    nr.secondSucceeded = false;
    nr.secondReason = "Neural Rendering second pass: " + std::move(reason);
    LOG_ERROR("{}; unmodified game colour retained. Disable Second pass to use the first pass.", nr.secondReason);
    return false;
}

enum class SecondPassPreparation { ready, created, failed };
SecondPassPreparation PrepareSecondPass(NrPerHandle& nr, unsigned int sourceHandleId,
    ID3D12Device* device, ID3D12GraphicsCommandList* cmdList,
    ID3D12GraphicsCommandList* submissionList, DXGI_FORMAT format,
    unsigned int workWidth, unsigned int workHeight, unsigned int createFlags,
    bool hdr, const NrConfiguration& cfg)
{
    if (!cfg.DlssNrSecondPass.value_or_default()) return SecondPassPreparation::ready;
    if (nr.second && nr.second->output) {
        const auto desc = nr.second->output->GetDesc();
        if (desc.Width != workWidth || desc.Height != workHeight || desc.Format != format ||
            ShouldRebuildForTuning(*nr.second, cfg, true)) ParkSecondPass(nr);
    }
    if (nr.secondFailed) return SecondPassPreparation::failed;
    if (!nr.second) nr.second = std::make_unique<NrModelFeature>();
    auto& second = *nr.second;
    if (!second.output) second.output = CreateScratch(device, format, workWidth, workHeight);
    if (!nr.secondClamp) nr.secondClamp = CreateScratch(device, format, workWidth, workHeight);
    if (!second.output || !nr.secondClamp) {
        FailSecondPass(nr, "working texture allocation failed");
        return SecondPassPreparation::failed;
    }
    if (second.HasModel()) return SecondPassPreparation::ready;
    RecordBuiltTuning(second, cfg, true); // retain the failed key, never retry it every frame
    if (xrfg::neural_hosted::is_hosted_preset(second.builtPreset)) {
        std::string hostError;
        if (!CreateHostedFeature(second, device, workWidth, workHeight, second.builtPreset, hostError)) {
            FailSecondPass(nr, std::move(hostError));
            return SecondPassPreparation::failed;
        }
        second.reset = true;
        nr.secondSucceeded = false;
        LOG_INFO("DLSS-NR hosted second pass created handle {} model '{}' ({}) at {}x{}; independent history",
            sourceHandleId, xrfg::neural_hosted::preset_name(second.builtPreset),
            second.builtPreset, workWidth, workHeight);
        return SecondPassPreparation::ready;
    }
    if (!EnsureHandleParams(second, device)) {
        FailSecondPass(nr, g_runtime.reason);
        return SecondPassPreparation::failed;
    }
    auto snippet = FindNgxModelDll(g_dllDir, Util::ExePath().remove_filename());
    if (!snippet) {
        FailSecondPass(nr, "nvngx_dlssnr.dll was not found in %LOCALAPPDATA%\\ofxr-bridge, OFXR\\ofxr, or the game folder");
        return SecondPassPreparation::failed;
    }
    g_runtime.setContract(second.params, workWidth, workHeight, workWidth, workHeight,
                          createFlags, hdr ? 1 : 0, 0);
    SetExtras(second.params, cfg, nullptr, nullptr, 0, 0, 0, 0, second.builtGlobalTone);
    MarkNrRecorded(sourceHandleId, submissionList, /*requireImmediateRetire=*/true);
    second.feature = g_runtime.create(snippet->wstring().c_str(), NrApplicationDataPath().c_str(),
        device, cmdList, second.params, workWidth, workHeight,
        (int)second.builtPreset, second.builtIntensity,
        (int)second.builtStyle, second.builtLocalStructure,
        second.builtLocalTone, second.builtSkinStructure,
        second.builtAutoMask ? 1 : 0, 0);
    if (!second.feature) {
        const auto result = static_cast<unsigned>(g_runtime.lastCreate ? *g_runtime.lastCreate : 0);
        FailSecondPass(nr, std::format("model creation failed (0x{:X}, {})", result, NgxResultName(result)));
        return SecondPassPreparation::failed;
    }
    second.reset = true;
    nr.secondSucceeded = false;
    LOG_INFO("DLSS-NR second pass created handle {} feature {:X} at {}x{}; {} preset {}, intensity {}, style {}, independent history",
        sourceHandleId, (size_t)second.feature, workWidth, workHeight,
        cfg.DlssNrSecondPassCustom.value_or_default() ? "custom" : "shared",
        second.builtPreset, second.builtIntensity, second.builtStyle);
    return SecondPassPreparation::created;
}

// Copies are recorded on the exact model list, with the known state restored.
// The existing F8 recorder attaches its completion fence AFTER actual submission.
void NrCaptureImage(std::uint64_t serial,unsigned handle,const char* stage,
    ID3D12Device* device,ID3D12GraphicsCommandList* list,ID3D12Resource* image,
    D3D12_RESOURCE_STATES state,unsigned x=0,unsigned y=0,unsigned w=0,unsigned h=0)
{
    if(!serial || !image)return;
    xrfg::TwoFrameImageInfo info{};info.stage=stage;info.stream=handle;info.capture_serial=serial;
    info.swapchain=reinterpret_cast<std::uint64_t>(image);info.x=x;info.y=y;
    const auto desc=image->GetDesc();info.width=w?w:static_cast<unsigned>(desc.Width);info.height=h?h:desc.Height;
    xrfg::two_frame_capture_record_ng_x(info,device,list,image,state);
}
bool FailNrStage(const char* stage,unsigned handle) {
    static std::string reason;reason=std::format("NR {} failed for view {}; no model result applied",stage,handle);
    g_runtime.failed=true;g_runtime.reason=reason.c_str();
    LOG_ERROR("{}",g_runtime.reason);return false;
}
bool ShouldUseAutoExposure(const NrConfiguration& cfg, bool isHdrBuffer, DXGI_FORMAT format, float& outMinScale)
{
    outMinScale = 1.0f;
    if (!isHdrBuffer) return false;
    const uint32_t mode = cfg.DlssNrExposureMode.value_or_default();
    if (mode == 1u) return false; // Manual paper white
    if (mode == 2u) { outMinScale = 0.125f; return true; } // Auto (all linear HDR, lifts dark scenes)
    return format == DXGI_FORMAT_R11G11B10_FLOAT; // 0 = Format default
}

bool PrepareNrExposure(NrPerHandle& nr,unsigned handle,ID3D12Device* device,
    ID3D12GraphicsCommandList* list,ID3D12Resource* source,bool active,float minScale=1.0f) {
    if(!active)return true;
    if(!nr.exposure) {nr.exposure=CreateScratch(device,DXGI_FORMAT_R32_FLOAT,1,1);nr.exposureInitialized=false;}
    if(!nr.exposure)return FailNrStage("HDR exposure allocation",handle);
    DlssNrConstants c{};c.Mode=DlssNrMode_MeasureExposure;c.Width=c.Height=1;
    c.MaxRatio=minScale;
    c.Passthrough=(!nr.exposureInitialized || nr.reset)?1:0;
    if(!nr.compose->Dispatch(list,c,source,nullptr,nullptr,nullptr,nullptr,nr.exposure,nullptr))return FailNrStage("HDR exposure measurement",handle);
    Barrier(list,nr.exposure,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,L"NR measured HDR exposure ready");
    nr.exposureInitialized=true;
    NrCaptureImage(nr.captureSerial,handle,"nr_exposure_scale",device,list,nr.exposure,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    return true;
}
int EvaluateNrCaptured(std::uint64_t serial,unsigned handle,bool before,unsigned pass,
    const NrConfiguration& cfg,ID3D12Device* device,bool hdr,
    ID3D12GraphicsCommandList* list,NrModelFeature& model,NVSDK_NGX_Parameter* parameters,
    ID3D12Resource* color,ID3D12Resource* depth,ID3D12Resource* motion,ID3D12Resource* output,
    unsigned width,unsigned height,unsigned guideWidth,unsigned guideHeight,int inverted,int reset,
    float intensity,int style,float structure,float tone,float skin,int mask,float scaleX,float scaleY,
    std::string* hostedError = nullptr)
{
    const auto readable=D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    NrCaptureImage(serial,handle,pass==1?"nr_pass1_color":"nr_pass2_color",device,list,color,readable);
    NrCaptureImage(serial,handle,pass==1?"nr_pass1_depth":"nr_pass2_depth",device,list,depth,readable);
    NrCaptureImage(serial,handle,pass==1?"nr_pass1_motion":"nr_pass2_motion",device,list,motion,readable);
    int result = NVSDK_NGX_Result_Fail;
    if (model.host != nullptr) {
        try {
            NrHost::Settings hs{};
            hs.style = static_cast<unsigned>(std::clamp(style, 0, 2));
            hs.intensity = intensity;
            hs.structure = structure;
            hs.tone = tone;
            hs.skin = skin;
            hs.autoMask = mask != 0;
            const float rx = guideWidth ? (static_cast<float>(width) / static_cast<float>(guideWidth)) : 1.0f;
            const float ry = guideHeight ? (static_cast<float>(height) / static_cast<float>(guideHeight)) : 1.0f;
            hs.mvScaleX = scaleX * rx;
            hs.mvScaleY = scaleY * ry;
            model.host->Evaluate(list, color, motion, output, hs, reset != 0);
            result = NVSDK_NGX_Result_Success;
        } catch (const std::exception& e) {
            if (hostedError) *hostedError = e.what();
            LOG_ERROR("DLSS-NR hosted evaluation failed (handle {}, pass {}): {}", handle, pass, e.what());
            result = static_cast<int>(NVSDK_NGX_Result_FAIL_PlatformError);
        } catch (...) {
            if (hostedError) *hostedError = "unknown hosted evaluation error";
            LOG_ERROR("DLSS-NR hosted evaluation failed (handle {}, pass {}): unknown exception", handle, pass);
            result = static_cast<int>(NVSDK_NGX_Result_FAIL_PlatformError);
        }
    } else {
        result = g_runtime.evaluate(list,model.feature,parameters,color,depth,motion,output,width,height,
            guideWidth,guideHeight,inverted,reset,intensity,style,structure,tone,skin,mask,scaleX,scaleY);
    }
    if(serial) {
        if(result==NVSDK_NGX_Result_Success)
            NrCaptureImage(serial,handle,pass==1?"nr_pass1_output":"nr_pass2_output",device,list,output,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        xrfg::TwoFrameNrEvaluation info{};info.serial=serial;info.handle=handle;info.pass=pass;
        info.before_sr=before;info.feature=reinterpret_cast<std::uint64_t>(model.host ? static_cast<void*>(model.host.get()) : model.feature);
        info.parameters=reinterpret_cast<std::uint64_t>(parameters);
        info.width=width;info.height=height;info.guide_width=guideWidth;info.guide_height=guideHeight;
        unsigned flags{};if(parameters)parameters->Get(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags,&flags);info.flags=flags;
        info.hdr=hdr;
        info.result=static_cast<unsigned>(result);info.reset=reset!=0;info.depth_inverted=inverted!=0;
        info.resources={reinterpret_cast<std::uint64_t>(color),reinterpret_cast<std::uint64_t>(depth),reinterpret_cast<std::uint64_t>(motion),reinterpret_cast<std::uint64_t>(output)};
        const char* names[]={"DLSSNR.Color","DLSSNR.Depth","DLSSNR.MVec","DLSSNR.Output"};
        const char* tuning[]={"DLSSNR.Intensity","DLSSNR.LocalStructureStrength","DLSSNR.LocalToneStrength","DLSSNR.SkinStructureStrength"};
        info.tuning={intensity,structure,tone,skin};
        if(parameters) {
            for(unsigned i=0;i<4;++i) {
                ID3D12Resource* resource{};auto readResult=parameters->Get(names[i],&resource);
                if(readResult==NVSDK_NGX_Result_Success)info.parameter_resources[i]=reinterpret_cast<std::uint64_t>(resource);
                else {void* pointer{};readResult=parameters->Get(names[i],&pointer);
                    if(readResult==NVSDK_NGX_Result_Success)info.parameter_resources[i]=reinterpret_cast<std::uint64_t>(pointer);
                    else {unsigned long long value{};readResult=parameters->Get(names[i],&value);info.parameter_resources[i]=value;}}
                info.parameter_resource_results[i]=static_cast<unsigned>(readResult);
                info.parameter_tuning_results[i]=static_cast<unsigned>(parameters->Get(tuning[i],&info.parameter_tuning[i]));
            }
        }
        info.motion_scale_x=scaleX;info.motion_scale_y=scaleY;info.working_scale=cfg.DlssNrWorkingScale.value_or_default();
        info.white_point=cfg.DlssNrWhitePointScale.value_or_default();info.transfer=cfg.DlssNrTransferStrength.value_or_default();
        info.colour=cfg.DlssNrColourStrength.value_or_default();info.preset=model.builtPreset;info.style=style;
        info.debug_view=cfg.DlssNrDebugView.value_or_default();info.compare=cfg.DlssNrCompare.value_or_default();
        info.auto_mask=mask!=0;info.second_pass=cfg.DlssNrSecondPass.value_or_default();
        xrfg::two_frame_capture_nr_evaluation(info);
    }
    return result;
}

bool EvaluateSecondPass(NrPerHandle& nr, unsigned int sourceHandleId,
    ID3D12Device* device, ID3D12GraphicsCommandList* list,
    ID3D12Resource* depth, ID3D12Resource* motion,
    unsigned int workWidth, unsigned int workHeight, unsigned int guideWidth,
    unsigned int guideHeight, unsigned int createFlags, bool hdr,
    float mvScaleX, float mvScaleY, const NrConfiguration& cfg)
{
    auto& second = *nr.second;
    NVSDK_NGX_Parameter* parameters = nullptr;
    if (second.host == nullptr) {
        parameters = EvaluateParamsForCommandList(second, list, device);
        if (!parameters) return FailSecondPass(nr, g_runtime.reason);
        g_runtime.setContract(parameters, workWidth, workHeight, workWidth, workHeight,
                              createFlags, hdr ? 1 : 0, 0);
        SetExtras(parameters, cfg, nullptr, nullptr, 0, 0, 0, 0);
    }
    second.reset = second.reset || nr.reset;
    struct Operations {
        NrPerHandle& nr;
        ID3D12Device* device;
        NrModelFeature& second;
        unsigned int handle;
        ID3D12GraphicsCommandList* list;
        NVSDK_NGX_Parameter* parameters;
        ID3D12Resource* depth;
        ID3D12Resource* motion;
        unsigned int width, height, guideWidth, guideHeight;
        bool hdr;
        float mvScaleX, mvScaleY;
        const NrConfiguration& cfg;
        void first_readable() {
            Barrier(list, nr.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"NR pass1 output ready for clamp");
        }
        void restore_first() {
            Barrier(list, nr.output, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"NR pass1 output reusable");
        }
        bool clamp() {
            DlssNrConstants constants{};
            constants.Mode = DlssNrMode_ClampEncoded;
            constants.Width = width; constants.Height = height;
            DredScope stage(list, L"OFXR NR second pass finite encoded clamp");
            if (nr.compose->Dispatch(list, constants, nr.output, nullptr, nullptr, nullptr, nullptr,
                                     nr.secondClamp, nullptr)) return true;
            return FailSecondPass(nr, "encoded colour clamp could not run");
        }
        void clamp_readable() {
            Barrier(list, nr.secondClamp, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"NR pass2 input ready");
        }
        void restore_clamp() {
            Barrier(list, nr.secondClamp, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"NR pass2 clamp reusable");
        }
        bool evaluate() {
            if (NrFlightTrace::RecordingEnabled()) {
                wchar_t receipt[256]{};
                swprintf_s(receipt, L"NR_MODEL_PASS2 handle=%u feature=%p params=%p color=%p depth=%p motion=%p output=%p reset=%u",
                    handle, second.host ? static_cast<void*>(second.host.get()) : second.feature, parameters, nr.secondClamp, depth, motion, second.output,
                    second.reset ? 1u : 0u);
                NrFlightTrace::Write("NR_MODEL_PASS2", list, receipt);
            }
            DredScope stage(list, L"OFXR NR independent second model");
            std::string hostErr;
            const auto result = EvaluateNrCaptured(nr.captureSerial,handle,nr.captureBeforeSr,2,cfg,device,hdr,
                list, second, parameters, nr.secondClamp,
                depth, motion, second.output, width, height, guideWidth, guideHeight,
                nr.guideDepthInverted ? 1 : 0, second.reset ? 1 : 0,
                second.builtIntensity, (int)second.builtStyle,
                second.builtLocalStructure, second.builtLocalTone,
                second.builtSkinStructure, second.builtAutoMask ? 1 : 0,
                mvScaleX, mvScaleY, &hostErr);
            if (result != NVSDK_NGX_Result_Success)
                return FailSecondPass(nr, !hostErr.empty() ? hostErr : std::format("model evaluation failed (0x{:X}, {})",
                    static_cast<unsigned>(result), NgxResultName(static_cast<unsigned>(result))));
            second.reset = false;
            return true;
        }
    } operations{nr, device, second, sourceHandleId, list, parameters, depth, motion,
        workWidth, workHeight, guideWidth, guideHeight, hdr, mvScaleX, mvScaleY, cfg};
    nr.secondSucceeded = DlssNr::RunOptionalSecondPass(true, operations);
    return nr.secondSucceeded;
}

} // namespace

namespace DlssNr
{
// Guards the module's state. Every caller is now on the game's render thread, so this is no longer
// holding two threads apart -- but the D3D11-on-D3D12 bridge enters from its own call site, and the
// cost is a CPU-side lock on a path that already records command lists.
std::mutex g_nrMutex;

void RetryAfterFailure()
{
    g_runtime.failed = false;
    g_runtime.reason = "";
    g_runtime.ownedReason.clear();

    for (auto& [handleId, nr] : g_nrByHandle) {
        nr.reset = true;
        if (nr.second) nr.second->reset = true;
        nr.secondFailed = nr.secondSucceeded = false;
        nr.secondReason.clear();
    }
}

// Every way out of the pass before it does anything is silent on purpose -- an evaluate that carries
// no depth is normal and would otherwise print every frame forever. That silence is fine until the
// pass does nothing at all and the log has no opinion about why.
//
// So each distinct reason is reported once. Once, not once per frame.
void ReportSkipOnce(const char* reason)
{
    static std::set<std::string> seen;

    if (seen.insert(reason).second)
        LOG_INFO("DLSS-NR did not run: {}", reason);
}

std::vector<NrSubmissionReceipt> TakeCommandListSubmissionReceipts(
    unsigned int commandListCount, ID3D12CommandList* const* commandLists)
{
    std::vector<NrSubmissionReceipt> receipts;
    if (commandLists == nullptr)
        return receipts;
    {
        std::lock_guard<std::mutex> lock(g_nrFlightMutex);
        if (!g_nrSubmissionLedger.HasRecordings()) return receipts;
    }
    std::vector<Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList>> nativeLists;
    nativeLists.reserve(commandListCount);
    for (unsigned int i = 0; i < commandListCount; ++i)
        nativeLists.push_back(NrNativeCommandList(commandLists[i]));
    std::lock_guard<std::mutex> lock(g_nrFlightMutex);
    for (unsigned int i = 0; i < commandListCount; ++i)
    {
        if (!nativeLists[i]) continue;
        auto detached = g_nrSubmissionLedger.Detach(nativeLists[i].Get());
        receipts.insert(receipts.end(), detached.begin(), detached.end());
    }
    for (const auto& receipt : receipts)
    {
        if (!NrFlightTrace::RecordingEnabled()) break;
        wchar_t label[160] {};
        swprintf_s(label, L"NR_DETACH handle=%u recording=%llu", receipt.handle, receipt.recording);
        NrFlightTrace::Write("NR_DETACH", static_cast<ID3D12GraphicsCommandList*>(receipt.list), label);
    }
    return receipts;
}

void CompleteCommandListSubmission(ID3D12CommandQueue* queue,
                                   const std::vector<NrSubmissionReceipt>& receipts)
{
    if (queue == nullptr || receipts.empty())
        return;
    std::lock_guard<std::mutex> lock(g_nrFlightMutex);

    NrQueueFence& queueFence = g_nrQueueFences[queue];
    if (queueFence.fence == nullptr)
    {
        Microsoft::WRL::ComPtr<ID3D12Device> device;
        if (FAILED(queue->GetDevice(IID_PPV_ARGS(device.ReleaseAndGetAddressOf()))) || device == nullptr ||
            FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                       IID_PPV_ARGS(queueFence.fence.ReleaseAndGetAddressOf()))))
        {
            g_nrRetirementSignalFailed.store(true, std::memory_order_release);
            LOG_ERROR("OFXR-BRIDGE V449 DLSS-NR could not create its submission-retirement fence");
            return;
        }
        queueFence.queue = queue;
        LOG_INFO("OFXR-BRIDGE V449 DLSS-NR retirement fence attached to game queue {:X}", (size_t) queue);
    }

    const unsigned long long fenceValue = ++queueFence.nextValue;
    const HRESULT signalResult = queue->Signal(queueFence.fence.Get(), fenceValue);
    if (FAILED(signalResult))
    {
        g_nrRetirementSignalFailed.store(true, std::memory_order_release);
        LOG_ERROR("OFXR-BRIDGE V449 DLSS-NR could not signal its submission-retirement fence: 0x{:X}",
                  (unsigned int) signalResult);
        return;
    }

    for (const auto& receipt : receipts)
    {
        const auto token=std::static_pointer_cast<NrRetirementToken>(receipt.lifetime);
        if(!token||!token->awaitingSubmission||token->recording!=receipt.recording||
            token->handle!=receipt.handle||token->list!=receipt.list)continue;
        token->awaitingSubmission=false;token->fence=queueFence.fence;token->fenceValue=fenceValue;
        if(token->evaluated && !token->abandoned)
            g_nrLastSubmittedMs.store(GetTickCount64(),std::memory_order_release);
        // A native handle may have been retired after recording but before the
        // game submits. Its detached receipt still retires the captured token.
        (void)g_nrSubmissionLedger.Complete(receipt);
        const auto found = g_nrFlights.find(receipt.handle);
        if (found == g_nrFlights.end() || found->second.recording != receipt.recording)
            continue;

        found->second.awaitingSubmission = false;
        found->second.recordedList = nullptr;
        found->second.fence = queueFence.fence;
        found->second.fenceValue = fenceValue;
        const bool mustRetire = found->second.recordingRequiresRetire;
        found->second.recordingRequiresRetire = false;
        if (found->second.retirement)
        {
            found->second.retirement->awaitingSubmission = false;
            found->second.retirement->fence = queueFence.fence;
            found->second.retirement->fenceValue = fenceValue;
        }
        found->second.submitted.push_back(NrSubmittedFlight{
            queueFence.fence, fenceValue, mustRetire, found->second.retirement
        });
        while (found->second.submitted.size() > NrHandleFlight::kMaxInFlightEvaluations + 2)
        {
            const auto& front = found->second.submitted.front();
            if (front.fence && front.fenceValue != 0 &&
                !DlssNr::NrFenceRetired(front.fence->GetCompletedValue(), front.fenceValue))
                break;
            found->second.submitted.pop_front();
        }
        if (NrFlightTrace::RecordingEnabled()) {
            wchar_t label[220] {};
            swprintf_s(label, L"NR_SUBMIT handle=%u recording=%llu queue=%p fence=%p value=%llu completed=%llu",
                       receipt.handle, receipt.recording, queue, queueFence.fence.Get(), fenceValue,
                       queueFence.fence->GetCompletedValue());
            NrFlightTrace::Write("NR_SUBMIT", static_cast<ID3D12GraphicsCommandList*>(receipt.list), label);
        }
    }
}

void ReleaseForHandleLocked(unsigned int sourceHandleId);

void RetireInactiveStageHandlesLocked(bool keepPostTonemap)
{
    std::vector<unsigned int> stale;
    for (const auto& [id, unused] : g_nrByHandle) {
        (void)unused;
        if (IsPostTonemapHandleId(id) != keepPostTonemap) stale.push_back(id);
    }
    for (unsigned int id : stale) ReleaseForHandleLocked(id);
    if (!stale.empty() && !g_nrRetired.empty()) TickNrRetired();
}

void RetireMismatchedPostTonemapHandlesLocked(unsigned int activeViewId)
{
    const bool activePerEye = (activeViewId == 0xF0000001u || activeViewId == 0xF0000002u);
    std::vector<unsigned int> stale;
    for (const auto& [id, unused] : g_nrByHandle) {
        (void)unused;
        if (!IsPostTonemapHandleId(id) || id == activeViewId) continue;
        const bool isPerEye = (id == 0xF0000001u || id == 0xF0000002u);
        if (isPerEye != activePerEye) stale.push_back(id);
    }
    for (unsigned int id : stale) ReleaseForHandleLocked(id);
    if (!stale.empty() && !g_nrRetired.empty()) TickNrRetired();
}

void EvaluateBeforeUpscale(unsigned int sourceHandleId, ID3D12GraphicsCommandList* cmdList,
                          const NVSDK_NGX_Parameter* params, ID3D12CommandQueue* timingQueue,
                          int explicitEye)
{
    std::lock_guard<std::mutex> nrLock(g_nrMutex);
    const NrConfiguration& cfg = *NrConfiguration::Instance();

    if (cfg.DlssNrInjectPoint.value_or_default() != 0u) return;

    if (!cfg.DlssNrEnabled.value_or_default())
    {
        ReportSkipOnce("it is switched off");
        return;
    }

    RetireInactiveStageHandlesLocked(false);
    NrRetirementScope retirementScope(sourceHandleId);

    if (g_runtime.failed || cmdList == nullptr || params == nullptr)
    {
        ReportSkipOnce(g_runtime.failed ? "it already failed this session"
                                        : "no command list or no parameter block");
        return;
    }

    NrPerHandle& nr = g_nrByHandle[sourceHandleId];
    // Preserve one-frame reset pulses even when native identity is unavailable.
    CaptureSourceHistoryReset(nr, sourceHandleId, params);
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> submissionList;
    {
        submissionList = NrNativeCommandList(cmdList);
        if (!submissionList) { ReportSkipOnce("native command-list identity unavailable"); return; }
    }
    ID3D12Resource* target = GetResource(params, NVSDK_NGX_Parameter_Color, "DLSSD.Color");
    ID3D12Resource* srOutput = GetResource(params, NVSDK_NGX_Parameter_Output, "DLSSD.Output");
    ID3D12Resource* depth = GetResource(params, NVSDK_NGX_Parameter_Depth, "DLSSD.Depth");
    ID3D12Resource* motion = GetResource(params, NVSDK_NGX_Parameter_MotionVectors, "DLSSD.MotionVectors");

    // Without all three there is nothing to run on. This is not a failure -- some evaluates legitimately
    // carry none of it -- so it stays quiet and tries again next frame.
    if (target == nullptr || depth == nullptr || motion == nullptr)
    {
        ReportSkipOnce(target == nullptr    ? "the parameters carried no pre-SR color texture"
                       : depth == nullptr   ? "the parameters carried no depth"
                                            : "the parameters carried no motion vectors");
        return;
    }

    ID3D12Device* device = nullptr;

    if (FAILED(target->GetDevice(IID_PPV_ARGS(&device))) || device == nullptr)
    {
        ReportSkipOnce("the output texture belongs to no D3D12 device");
        return;
    }

    // The source handle is the temporal identity. Witcher VR evaluates two same-sized DLSS features
    // in strict left/right alternation; keying only on dimensions made both eyes share one NR history.
    if (g_nrRetirementSignalFailed.load(std::memory_order_acquire))
    {
        g_runtime.failed = true;
        g_runtime.reason = "the NR submission-retirement fence failed";
        LOG_ERROR("DLSS-NR unavailable: {}", g_runtime.reason);
        device->Release();
        return;
    }

    if (!RetirePreviousNrEvaluate(sourceHandleId))
    {
        nr.reset = true;
        device->Release();
        return;
    }

    BindNrDevice(nr,device);

    if (!DlssNr::CommandListStateTracker::instance().ensure_ready(submissionList.Get())) {
        device->Release();
        return;
    }

    DlssNr::CommandListStateTracker::RestoreSummary restoreSummary{};
    struct NrStateRestoreLogger {
        DlssNr::CommandListStateTracker::RestoreSummary& summary;
        ~NrStateRestoreLogger() {
            static std::atomic_uint logs{0};
            if (summary.restored && logs.fetch_add(1, std::memory_order_relaxed) < 4)
                LOG_INFO("DLSS-NR restored command-list state heaps={} compute_rs={} root_args={} graphics_rs={} pso={} hooks=0x{:X}",
                         summary.heaps, summary.compute_rs, summary.root_args,
                         summary.graphics_rs, summary.pso,
                         DlssNr::CommandListStateTracker::instance().hook_mask());
        }
    } nrStateRestoreLogger{restoreSummary};
    DlssNr::CommandListStateTracker::Scope commandListStateScope(cmdList, submissionList.Get(), &restoreSummary);

    const D3D12_RESOURCE_DESC desc = target->GetDesc();
    const auto allocationWidth = (unsigned int) desc.Width;
    const auto allocationHeight = desc.Height;
    const bool targetSupportsUav = (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0;

    // V23030's authoritative render subrect now determines NR color AND guide extent. The allocation
    // may be padded to display size. Never infer the model size from that allocation or a partial pair.
    unsigned int guideWidth = 0;
    unsigned int guideHeight = 0;

    const bool hasRenderSubrect =
        params->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, &guideWidth) ==
            NVSDK_NGX_Result_Success &&
        params->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, &guideHeight) ==
            NVSDK_NGX_Result_Success &&
        guideWidth != 0 && guideHeight != 0;

    RenderExtent generic {};
    if (!hasRenderSubrect)
    {
        params->Get(NVSDK_NGX_Parameter_Width, &generic.width);
        params->Get(NVSDK_NGX_Parameter_Height, &generic.height);
    }

    const auto active = BeforeSrExtent({guideWidth, guideHeight}, hasRenderSubrect, generic,
                                       {allocationWidth, allocationHeight});
    unsigned int width = active.width;
    unsigned int height = active.height;
    guideWidth = width;
    guideHeight = height;

    unsigned int createFlags=0;
    params->Get(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags,&createFlags);
    // Each native DLSS handle owns a view and its own temporal history. Colour,
    // depth and motion can occupy DIFFERENT regions of shared 2D atlases.
    const auto origin=[&](const char* key){unsigned v{};params->Get(key,&v);return v;};
    unsigned colorX=origin(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X);
    unsigned colorY=origin(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_Y);
    const auto depthDesc=depth->GetDesc(),motionDesc=motion->GetDesc();
    const auto separate2D=[](const D3D12_RESOURCE_DESC& d){return
        d.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.DepthOrArraySize==1 && d.SampleDesc.Count==1;};
    unsigned depthX=origin(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X);
    unsigned depthY=origin(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y);
    unsigned motionX=origin(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X);
    unsigned motionY=origin(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y);
    const bool lowMotion=(createFlags&NVSDK_NGX_DLSS_Feature_Flags_MVLowRes)!=0;
    const auto outputDesc=srOutput?srOutput->GetDesc():desc;
    unsigned declaredOutputWidth{},declaredOutputHeight{};
    params->Get(NVSDK_NGX_Parameter_OutWidth,&declaredOutputWidth);
    params->Get(NVSDK_NGX_Parameter_OutHeight,&declaredOutputHeight);
    const auto display=DlssNr::DeclaredOutputExtent({declaredOutputWidth,declaredOutputHeight},
        {unsigned(outputDesc.Width),outputDesc.Height});
    const unsigned outputX=origin(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X);
    const unsigned outputY=origin(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y);
    unsigned motionWidth=lowMotion?width:display.width;
    unsigned motionHeight=lowMotion?height:display.height;
    const auto fullPreWidth = width, fullPreHeight = height;
    DlssNr::NrFoveatedSubrectEyeInputs eyeInputs{};
    eyeInputs.colorX = colorX;
    eyeInputs.colorWidth = fullPreWidth;
    eyeInputs.colorHeight = fullPreHeight;
    eyeInputs.colorTextureWidth = static_cast<unsigned int>(desc.Width);
    eyeInputs.colorTextureHeight = desc.Height;
    eyeInputs.depthX = depthX;
    eyeInputs.depthWidth = fullPreWidth;
    eyeInputs.depthHeight = fullPreHeight;
    eyeInputs.depthTextureWidth = static_cast<unsigned int>(depthDesc.Width);
    eyeInputs.depthTextureHeight = depthDesc.Height;
    eyeInputs.outputX = outputX;
    eyeInputs.outputWidth = display.width;
    eyeInputs.outputHeight = display.height;
    eyeInputs.outputTextureWidth = static_cast<unsigned int>(outputDesc.Width);
    eyeInputs.outputTextureHeight = outputDesc.Height;
    eyeInputs.motionX = motionX;
    eyeInputs.motionWidth = motionWidth;
    eyeInputs.motionHeight = motionHeight;
    eyeInputs.motionTextureWidth = static_cast<unsigned int>(motionDesc.Width);
    eyeInputs.motionTextureHeight = motionDesc.Height;
    const int resolvedEye = ResolveNrHandleEye(
        nr, sourceHandleId, fullPreWidth, fullPreHeight, eyeInputs, explicitEye);
    const auto fovea = ComputeNrFoveatedCrop(nr, cfg, fullPreWidth, fullPreHeight, sourceHandleId, resolvedEye);
    DlssNr::GuideRegion foveaDepth{}, foveaMotion{};
    if (fovea.active) {
        const unsigned mxOff = static_cast<unsigned>(std::lround(
            static_cast<double>(fovea.x) * static_cast<double>(motionWidth) / static_cast<double>(fullPreWidth)));
        const unsigned myOff = static_cast<unsigned>(std::lround(
            static_cast<double>(fovea.y) * static_cast<double>(motionHeight) / static_cast<double>(fullPreHeight)));
        const unsigned mwCrop = std::max(1u, static_cast<unsigned>(std::lround(
            static_cast<double>(fovea.w) * static_cast<double>(motionWidth) / static_cast<double>(fullPreWidth))));
        const unsigned mhCrop = std::max(1u, static_cast<unsigned>(std::lround(
            static_cast<double>(fovea.h) * static_cast<double>(motionHeight) / static_cast<double>(fullPreHeight))));
        colorX += fovea.x;
        colorY += fovea.y;
        depthX += fovea.x;
        depthY += fovea.y;
        motionX += mxOff;
        motionY += myOff;
        width = fovea.w;
        height = fovea.h;
        guideWidth = fovea.w;
        guideHeight = fovea.h;
        motionWidth = mwCrop;
        motionHeight = mhCrop;
        foveaDepth = {depthX, depthY, fovea.w, fovea.h};
        foveaMotion = {motionX, motionY, motionWidth, motionHeight};
    }
    const std::array<unsigned,6> origins{colorX,colorY,depthX,depthY,motionX,motionY};
    if(!nr.inputOriginsKnown || nr.inputOrigins!=origins) {nr.reset=true;nr.inputOrigins=origins;nr.inputOriginsKnown=true;}
    const auto guide2D=[](const D3D12_RESOURCE_DESC& d){return d.Dimension==D3D12_RESOURCE_DIMENSION_TEXTURE2D && d.DepthOrArraySize>=1 && d.SampleDesc.Count==1;};
    if(!separate2D(desc) || !guide2D(depthDesc) || !guide2D(motionDesc) ||
        (desc.Flags&D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) ||
        !DlssNr::GuideFits({outputX,outputY,display.width,display.height},outputDesc.Width,outputDesc.Height) ||
        !DlssNr::GuideFits({colorX,colorY,width,height},desc.Width,desc.Height) ||
        !DlssNr::GuideFits({depthX,depthY,width,height},depthDesc.Width,depthDesc.Height) ||
        !DlssNr::GuideFits({motionX,motionY,motionWidth,motionHeight},motionDesc.Width,motionDesc.Height)) {
        ++nr.skippedLayouts;
        if(NrFlightTrace::Enabled() && (nr.skippedLayouts<=4 || nr.skippedLayouts%128==0))LOG_INFO("NR_VIEW skipped handle={} color={}x{} origin={},{} array={} depth={}x{} origin={},{} array={} motion={}x{} origin={},{} array={}",
            sourceHandleId,desc.Width,desc.Height,colorX,colorY,desc.DepthOrArraySize,
            depthDesc.Width,depthDesc.Height,depthX,depthY,depthDesc.DepthOrArraySize,
            motionDesc.Width,motionDesc.Height,motionX,motionY,motionDesc.DepthOrArraySize);
        device->Release();return;
    }
    const bool colorRegion= fovea.active || colorX!=0 || colorY!=0;
    const bool directTarget=targetSupportsUav && !colorRegion && !fovea.active;

    // The game states its depth convention in the flags it created its own feature with, so there is no
    // reason to assume one.
    const bool gameSaysInverted = (createFlags & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) != 0;
    const bool gameSaysHdr = (createFlags & NVSDK_NGX_DLSS_Feature_Flags_IsHDR) != 0;
    // PR #6 uses the SR output's color-space contract; keep this decision independent of inject point.
    const bool isHdrBuffer = gameSaysHdr &&
        FormatCanHoldLinearHdr(srOutput != nullptr ? srOutput->GetDesc().Format : desc.Format);

    nr.guideDepthInverted = gameSaysInverted;

    // And it states how its motion vectors are encoded. Inventing a resolution ratio here meant handing
    // the model vectors it could not interpret.
    float mvScaleX = 1.0f;
    float mvScaleY = 1.0f;

    if (params->Get(NVSDK_NGX_Parameter_MV_Scale_X, &mvScaleX) != NVSDK_NGX_Result_Success)
        mvScaleX = 1.0f;

    if (params->Get(NVSDK_NGX_Parameter_MV_Scale_Y, &mvScaleY) != NVSDK_NGX_Result_Success)
        mvScaleY = 1.0f;

    // V23030's motion encoding is preserved. WorkingScale is applied exactly once at evaluate.
    nr.guideMvScaleX = mvScaleX;
    nr.guideMvScaleY = mvScaleY;

    static bool reportedGuides = false;

    if (!reportedGuides)
    {
        reportedGuides = true;
        LOG_INFO("OFXR-BRIDGE V449 DLSS-NR BEFORE SR: depth {}, game motion vector scale {} x {}",
                 nr.guideDepthInverted ? "inverted" : "not inverted", nr.guideMvScaleX,
                 nr.guideMvScaleY);
    }


    if (AnyPassNeedsNgx(cfg) && !EnsureForwarder())
    {
        g_runtime.failed = true;
        LOG_ERROR("DLSS-NR unavailable: {}", g_runtime.reason);
        device->Release();
        return;
    }

    // WorkingScale is now relative to the active render extent, not the display extent.
    float workScale = cfg.DlssNrWorkingScale.value_or_default();
    workScale = workScale < 0.25f ? 0.25f : (workScale > 1.0f ? 1.0f : workScale);
    const auto workWidth = (unsigned int) (width * workScale + 0.5f);
    const auto workHeight = (unsigned int) (height * workScale + 0.5f);
    const bool reduced = workWidth != width || workHeight != height;

    ReleaseSurfacesIfFormatChanged(nr, desc.Format);

    const bool resolutionChanged = nr.width != width || nr.height != height ||
                                   nr.workWidth != workWidth || nr.workHeight != workHeight;

    // The model reads its tuning once, while the feature is built, so a changed setting only takes
    // effect when the feature is rebuilt. TuningMatchesFeature was written to notice that and then
    // never called, which is why every one of these controls appeared to do nothing until something
    // else -- a resolution change -- happened to force a rebuild by accident.
    const bool tuningChanged = ShouldRebuildForTuning(nr, cfg);

    if (nr.HasModel() && (resolutionChanged || tuningChanged))
    {
        // Parked rather than released: with frame generation the GPU can still be several frames
        // deep in work that references all of it.
        ParkNrFeature(nr.feature);
        ParkNrHost(nr.host);
        ParkNrParams(nr.params);
        ParkNrEvaluateParams(nr);
        ParkSecondPass(nr);

        // Only a resolution change invalidates the scratch textures. Tuning does not, and throwing
        // them away for it would mean a reallocation every time a slider moves.
        if (resolutionChanged)
        {
            ParkNrResource(nr.output);
            ParkNrResource(nr.colorCopy);
            ParkNrResource(nr.colorRegion);
            ParkNrResource(nr.hdrCopy);
            ParkNrResource(nr.resolveCopy);
            ParkNrResource(nr.foveaFeatherCopy);
            ParkNrResource(nr.colorSmall);
            ParkNrResource(nr.depthSmall);
            ParkNrResource(nr.motionSmall);
        }
    }

    if (nr.output == nullptr)
    {
        nr.output = CreateScratch(device, desc.Format, workWidth, workHeight);
        nr.colorCopy = CreateScratch(device, desc.Format, width, height);
        nr.hdrCopy = CreateScratch(device, desc.Format, width, height);
        nr.workWidth = workWidth;
        nr.workHeight = workHeight;
    }

    if(colorRegion && nr.colorRegion==nullptr)
        nr.colorRegion=CreateScratch(device,desc.Format,width,height);

    if (reduced && nr.colorSmall == nullptr)
        nr.colorSmall = CreateScratch(device, desc.Format, workWidth, workHeight);

    if (!directTarget && nr.resolveCopy == nullptr)
        nr.resolveCopy = CreateScratch(device, desc.Format, width, height);

    if (fovea.active && nr.foveaFeatherCopy == nullptr)
        nr.foveaFeatherCopy = CreateScratch(device, desc.Format, width, height);

    if (nr.output == nullptr || nr.colorCopy == nullptr || nr.hdrCopy == nullptr || (colorRegion && nr.colorRegion==nullptr) ||
        (reduced && nr.colorSmall == nullptr) || (!directTarget && nr.resolveCopy == nullptr) ||
        (fovea.active && nr.foveaFeatherCopy == nullptr))
    {
        g_runtime.failed = true;
        g_runtime.reason = "OFXR-BRIDGE V449 pre-SR scratch allocation failed";
        LOG_ERROR("DLSS-NR unavailable: {}", g_runtime.reason);
        device->Release();
        return;
    }

    const unsigned int pass1Preset = cfg.DlssNrPreset.value_or_default();
    const bool pass1Hosted = xrfg::neural_hosted::is_hosted_preset(pass1Preset);
    if (!pass1Hosted && !EnsureHandleParams(nr, device))
    {
        g_runtime.failed = true;
        LOG_ERROR("DLSS-NR unavailable: {}", g_runtime.reason);
        device->Release();
        return;
    }

    if (!nr.HasModel() && nr.output != nullptr && nr.colorCopy != nullptr &&
        nr.hdrCopy != nullptr)
    {
        if (pass1Hosted)
        {
            std::string hostError;
            if (!CreateHostedFeature(nr, device, workWidth, workHeight, pass1Preset, hostError))
            {
                SetRuntimeFailure(std::move(hostError));
                LOG_ERROR("DLSS-NR hosted create failed: {}", g_runtime.reason);
                device->Release();
                return;
            }
            nr.width = width;
            nr.height = height;
            nr.reset = true;
            RecordBuiltTuning(nr, cfg);
            LOG_INFO("OFXR-BRIDGE DLSS-NR BEFORE SR hosted handle {} model '{}' ({}) at {}x{} (work {}x{})",
                     sourceHandleId, xrfg::neural_hosted::preset_name(nr.builtPreset),
                     nr.builtPreset, width, height, workWidth, workHeight);
        }
        else
        {
            auto snippet = FindNgxModelDll(g_dllDir, Util::ExePath().remove_filename());

            if (!snippet.has_value())
            {
                g_runtime.failed = true;
                g_runtime.reason = "nvngx_dlssnr.dll was not found in %LOCALAPPDATA%\\ofxr-bridge, OFXR\\ofxr, or the game folder";
                LOG_ERROR("DLSS-NR unavailable: {}", g_runtime.reason);
                device->Release();
                return;
            }

            // The stable ReShade route invokes NR natively: model input and output have the same
            // dimensions, even when NR has first reduced both with WorkingScale. UI correction
            // is disabled because this path supplies no separate UI layer, matching the tested add-on.
            constexpr unsigned int uiCorrection = 0;
            g_runtime.setContract(nr.params, workWidth, workHeight, workWidth, workHeight, createFlags,
                                  isHdrBuffer ? 1 : 0, uiCorrection);
            SetExtras(nr.params, cfg, nullptr, nullptr, 0, 0, 0, 0);
            MarkNrRecorded(sourceHandleId, submissionList.Get(), /*requireImmediateRetire=*/true);
            nr.feature = g_runtime.create(
                snippet->wstring().c_str(), NrApplicationDataPath().c_str(), device,
                cmdList, nr.params, workWidth, workHeight,
                (int) cfg.DlssNrPreset.value_or_default(), cfg.DlssNrIntensity.value_or_default(),
                (int) cfg.DlssNrStyle.value_or_default(), cfg.DlssNrLocalStructure.value_or_default(),
                cfg.DlssNrLocalTone.value_or_default(), cfg.DlssNrSkinStructure.value_or_default(),
                cfg.DlssNrAutoMask.value_or_default() ? 1 : 0, (int) uiCorrection);

            if (nr.feature == nullptr)
            {
                g_runtime.failed = true;
                g_runtime.reason = "the model would not initialise";
                const auto initResult =
                    (unsigned int) (g_runtime.lastInit != nullptr ? *g_runtime.lastInit : 0);
                const auto createResult =
                    (unsigned int) (g_runtime.lastCreate != nullptr ? *g_runtime.lastCreate : 0);

                // Cast before formatting. These are ints, and "0x{:X}" on a negative int prints
                // 0x-452FFFFF, which no one can decode back to 0xBAD00001.
                LOG_ERROR("DLSS-NR create failed: init 0x{:X} ({}), create 0x{:X} ({})", initResult,
                          NgxResultName(initResult), createResult, NgxResultName(createResult));
                device->Release();
                return;
            }

            nr.width = width;
            nr.height = height;
            nr.reset = true;
            RecordBuiltTuning(nr, cfg);
            LogCreatePresetReadback(nr.params, nr.builtPreset);
            if (cfg.DlssNrSecondPass.value_or_default())
                static_cast<void>(PrepareSecondPass(nr, sourceHandleId, device, cmdList,
                    submissionList.Get(), desc.Format, workWidth, workHeight, createFlags, isHdrBuffer, cfg));
            LOG_INFO("OFXR-BRIDGE V449 DLSS-NR BEFORE SR handle {} running at {}x{}, guides {}x{} (preset {}, intensity {}, style {})",
                     sourceHandleId, width, height, guideWidth, guideHeight, nr.builtPreset,
                     nr.builtIntensity, nr.builtStyle);
            LOG_INFO("OFXR-BRIDGE V449 pre-SR allocation {}x{}, SR output {}x{}, copy resolve {}, create params {:X}, game params {:X}",
                     desc.Width, desc.Height, outputDesc.Width, outputDesc.Height, !targetSupportsUav,
                     (size_t) nr.params, (size_t) params);
            LOG_INFO("DLSS-NR contract: input/output {}x{}, native scale 1, upscaling off, create flags "
                     "0x{:X}, HDR {}, pre-exposure 1, exposure scale 1, UI correction off",
                     workWidth, workHeight, createFlags, isHdrBuffer ? "on" : "off");

            // Feature creation owns this recording; evaluate begins after it actually retires.
            device->Release();
            return;
        }
    }

    if (!nr.HasModel())
    {
        device->Release();
        return;
    }

    if (cfg.DlssNrSecondPass.value_or_default() &&
        PrepareSecondPass(nr, sourceHandleId, device, cmdList, submissionList.Get(), desc.Format,
            workWidth, workHeight, createFlags, isHdrBuffer, cfg) != SecondPassPreparation::ready) {
        device->Release();
        return;
    }

    // SR's input arrives shader-readable and must leave in that same state.
    // Whether the buffer the upscaler just wrote is linear HDR or an already tone-mapped picture is not
    // something to assume: the game says so, in the flags it created its own DLSS feature with. Running
    // the colour transform over a frame that has already been through a tonemapper is pure damage, and
    // skipping it on one that has not leaves the model reading ordinary values as enormously bright.
    static bool reportedHdr = false;

    if (!reportedHdr)
    {
        reportedHdr = true;
        LOG_INFO("DLSS-NR: the game's DLSS buffer is {} (create flags 0x{:X}), so the colour transform is {}",
                 isHdrBuffer ? "linear HDR" : "already tone-mapped", createFlags,
                 isHdrBuffer ? "on" : "off");
    }

    if (nr.compose == nullptr)
        nr.compose = std::make_shared<DlssNr_Dx12>("Neural Rendering", device);

    const bool haveCodec = nr.compose->IsInit();

    if (!haveCodec)
    {
        g_runtime.failed = true;
        g_runtime.reason = "the colour codec would not compile";
        LOG_ERROR("DLSS-NR unavailable: {}", g_runtime.reason);
        device->Release();
        return;
    }
    NrCodecRecording codecRecording(nr.compose);

    // What the upscaler produces is linear HDR with an open-ended range; the model was trained on
    // finished, sRGB-encoded frames. The white point is what maps one to the other, and it is a property
    // of the game's exposure rather than a number worth asking anyone to guess: measured means of 0.065,
    // 1.8 and 185 have all been seen in this one game.
    ++g_frames;
    TickNrRetired();
    CheckCaptureTrigger();

    if (CaptureRetired())
    {
        g_captureRetirements.clear();
        const auto captureDir = Util::DllPath().remove_filename() / "dlssnr-capture";
        const auto written = g_capture.write(captureDir);

        if (!written.empty())
            LOG_INFO("DLSS-NR wrote matched before/after frames to {}", written);
    }

    // Paper white, and nothing else. The frame is divided by this and encoded, and the soft knee
    // above 0.75 takes whatever is left over.
    //
    // It used to be divided by a white point measured from the frame -- around 3 in Cyberpunk -- which
    // was right for the old composition, where the encode had to be inverted and highlights therefore
    // had to survive it. Under the composition this now uses it is actively wrong twice over: the
    // model is handed a picture three times darker than it should see, and the highlight branch is
    // defeated. That branch hands back `originalLuma - proxyLuma`, the headroom the proxy could not
    // represent -- it exists precisely because the proxy is meant to clip. Normalising the highlights
    // away first leaves it nothing to give back.
    const float whitePoint = cfg.DlssNrWhitePointScale.value_or_default();

    DlssNrConstants encodeParams {};
    encodeParams.Mode = DlssNrMode_Encode;
    // A frame that is already display-referred is handed over untouched: the encode becomes a copy and
    // the resolve adds the model's edit back at full scale.
    encodeParams.Passthrough = isHdrBuffer ? 0u : 1u;
    encodeParams.WhitePoint = whitePoint;
    // Match only takes effect once a fit exists; until then the table is empty and the shader would
    // read a curve of zeros, so it falls back to the plain proxy.
    encodeParams.Width = width;
    encodeParams.Height = height;

    MarkNrRecorded(sourceHandleId, submissionList.Get());
    nr.captureSerial=xrfg::two_frame_capture_claim_nr(sourceHandleId);nr.captureBeforeSr=true;
    NrCaptureImage(nr.captureSerial,sourceHandleId,"nr_source_color",device,cmdList,target,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,colorX,colorY,width,height);
    float autoExposureMin = 1.0f;
    const bool autoExposure = ShouldUseAutoExposure(cfg, isHdrBuffer, desc.Format, autoExposureMin);
    ID3D12Resource* encodeSource=target;
    if(colorRegion) {
        Barrier(cmdList,target,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COPY_SOURCE,L"NR colour ROI source");
        Barrier(cmdList,nr.colorRegion,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_DEST,L"NR colour ROI staging");
        D3D12_TEXTURE_COPY_LOCATION src{},dst{};src.pResource=target;dst.pResource=nr.colorRegion;
        src.Type=dst.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        const D3D12_BOX box{colorX,colorY,0,colorX+width,colorY+height,1};
        cmdList->CopyTextureRegion(&dst,0,0,0,&src,&box);
        Barrier(cmdList,target,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,L"NR colour ROI source restore");
        Barrier(cmdList,nr.colorRegion,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,L"NR colour ROI ready");
        encodeSource=nr.colorRegion;
    }
    if(!PrepareNrExposure(nr,sourceHandleId,device,cmdList,encodeSource,autoExposure,autoExposureMin)) {
        if(colorRegion)Barrier(cmdList,nr.colorRegion,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,L"NR failed colour ROI reusable");
        device->Release();return;
    }
    bool encoded{};
    {
        DredScope stage(cmdList, L"OFXR standalone NR pre-SR encode");
        encoded=nr.compose->Dispatch(cmdList, encodeParams, encodeSource, nullptr, nullptr, nullptr, autoExposure?nr.exposure:nullptr,
                            nr.colorCopy, nr.hdrCopy);
    }

    if(colorRegion)Barrier(cmdList,nr.colorRegion,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
        D3D12_RESOURCE_STATE_UNORDERED_ACCESS,L"NR colour ROI reusable");

    if(!encoded){FailNrStage("colour encode",sourceHandleId);device->Release();return;}

    // The transitions double as the wait for the encode's writes.
    Barrier(cmdList, nr.colorCopy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"pre-SR-encode-color-ready");
    Barrier(cmdList, nr.hdrCopy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"pre-SR-encode-hdr-ready");

    // Below full resolution the model is shown a filtered shrink of the proxy; the edit it returns is
    // enlarged during the resolve while the frame underneath stays full size and untouched.
    NrCaptureImage(nr.captureSerial,sourceHandleId,"nr_encoded_color",device,cmdList,nr.colorCopy,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ID3D12Resource* modelInput = nr.colorCopy;

    if (reduced && nr.colorSmall != nullptr)
    {
        DlssNrConstants down {};
        down.Mode = DlssNrMode_Downsample;
        down.Width = workWidth;
        down.Height = workHeight;
        {
            DredScope stage(cmdList, L"OFXR-BRIDGE V449 DLSS-NR pre-SR downsample");
            if(!nr.compose->Dispatch(cmdList, down, modelInput, nullptr, nullptr, nullptr, nullptr,
                                nr.colorSmall, nullptr)){FailNrStage("model input downsample",sourceHandleId);device->Release();return;}
        }
        Barrier(cmdList, nr.colorSmall, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"pre-SR-downsample-ready");
        modelInput = nr.colorSmall;
    }

    ID3D12Resource* depthIn = PrivateNrGuide(device, cmdList, depth, &nr.depthClone, nr.reset);
    ID3D12Resource* motionIn = PrivateNrGuide(device, cmdList, motion, &nr.motionClone, nr.reset);

    if (depthIn == nullptr || motionIn == nullptr)
    {
        g_runtime.failed = true;
        g_runtime.reason = "the game's depth or motion vectors could not be made readable";
        LOG_ERROR("DLSS-NR unavailable: {}", g_runtime.reason);
        device->Release();
        return;
    }

    MatchedNrGuides matchedGuides;
    unsigned modelGuideWidth{},modelGuideHeight{};float modelScaleX{},modelScaleY{};
    if(!MatchPrivateNrGuides(nr,device,cmdList,params,guideWidth,guideHeight,display.width,display.height,
        workWidth,workHeight,createFlags,reduced,depthIn,motionIn,modelGuideWidth,modelGuideHeight,
        modelScaleX,modelScaleY,matchedGuides,
        fovea.active ? &foveaDepth : nullptr, fovea.active ? &foveaMotion : nullptr,
        nr.host != nullptr)) {
        g_runtime.reason="the private NR guide regions could not be matched";
        if(NrFlightTrace::Enabled())LOG_INFO("NR_VIEW guide refusal handle={} render={}x{} work={}x{}",sourceHandleId,guideWidth,guideHeight,workWidth,workHeight);
        device->Release();return;
    }

    NVSDK_NGX_Parameter* evaluateParams = nullptr;
    if (nr.host == nullptr)
    {
        evaluateParams = EvaluateParamsForCommandList(nr, cmdList, device);
        if (evaluateParams == nullptr)
        {
            g_runtime.failed = true;
            LOG_ERROR("DLSS-NR unavailable: {}", g_runtime.reason);
            device->Release();
            return;
        }

        g_runtime.setContract(evaluateParams, workWidth, workHeight, workWidth, workHeight, createFlags,
                              isHdrBuffer ? 1 : 0, 0);
        SetExtras(evaluateParams, cfg, nullptr, nullptr, 0, 0, 0, 0);
    }

    int result = 0;
    std::string hostedEvalError;
    {
        if (NrFlightTrace::RecordingEnabled()) {
        wchar_t modelReceipt[256] {};
        swprintf_s(modelReceipt, L"NR_MODEL handle=%u feature=%p params=%p color=%p depth=%p motion=%p output=%p reset=%u source=%u",
                   sourceHandleId, nr.host ? static_cast<void*>(nr.host.get()) : nr.feature, evaluateParams, modelInput, depthIn, motionIn, nr.output,
                   nr.reset ? 1u : 0u, nr.sourceReset ? 1u : 0u);
        NrFlightTrace::Write("NR_MODEL", cmdList, modelReceipt);
        }
        DredScope stage(cmdList, L"OFXR-BRIDGE V449 DLSS-NR pre-SR model");
        result = EvaluateNrCaptured(nr.captureSerial,sourceHandleId,nr.captureBeforeSr,1,cfg,device,isHdrBuffer,
            cmdList, nr, evaluateParams, modelInput, depthIn, motionIn, nr.output,
            workWidth, workHeight, modelGuideWidth, modelGuideHeight, nr.guideDepthInverted ? 1 : 0,
            nr.reset ? 1 : 0, nr.builtIntensity,
            (int) nr.builtStyle, nr.builtLocalStructure,
            nr.builtLocalTone, nr.builtSkinStructure,
            nr.builtAutoMask ? 1 : 0, modelScaleX, modelScaleY, &hostedEvalError);
    }
    if (result != NVSDK_NGX_Result_Success && !hostedEvalError.empty())
        SetRuntimeFailure(std::move(hostedEvalError));


    bool secondAccepted = !cfg.DlssNrSecondPass.value_or_default();
    ID3D12Resource* finalModelOutput = nr.output;
    if (result == NVSDK_NGX_Result_Success && cfg.DlssNrSecondPass.value_or_default()) {
        secondAccepted = EvaluateSecondPass(nr, sourceHandleId, device, cmdList, depthIn, motionIn,
            workWidth, workHeight, modelGuideWidth, modelGuideHeight, createFlags, isHdrBuffer,
            modelScaleX, modelScaleY, cfg);
        if (secondAccepted) finalModelOutput = nr.second->output;
    }
    nr.reset = false;

    // Once, a few seconds in, so it lands after the values have been written at least once.
    static bool tuningReported = false;

    if (!tuningReported && g_frames > 240 && evaluateParams != nullptr)
    {
        tuningReported = true;

        // At INFO, because whether the model actually took a value is the only way to tell a
        // control that does nothing from one that is not being written.
        auto report = [evaluateParams](const char* name, float wrote)
        {
            float value = 0.0f;
            const NVSDK_NGX_Result r = evaluateParams->Get(name, &value);
            LOG_INFO("DLSS-NR readback {} -> {} (we wrote {}, result 0x{:X})", name, value, wrote,
                     (uint32_t) r);
        };

        const NrConfiguration& rcfg = *NrConfiguration::Instance();
        report("DLSSNR.Intensity", rcfg.DlssNrIntensity.value_or_default());
        report("DLSSNR.LocalStructureStrength", rcfg.DlssNrLocalStructure.value_or_default());
        report("DLSSNR.LocalToneStrength", rcfg.DlssNrLocalTone.value_or_default());
        report("DLSSNR.SkinStructureStrength", rcfg.DlssNrSkinStructure.value_or_default());

        unsigned int style = 0;
        const NVSDK_NGX_Result styleResult =
            evaluateParams->Get("DLSSNR.Style", &style);
        LOG_DEBUG("DLSS-NR readback DLSSNR.Style -> {} (result 0x{:X})", style, (uint32_t) styleResult);

        // The preset is the last control whose arrival has never been checked, and three of them look
        // identical in play. Either it is not landing or the presets really are alike.
        unsigned int preset = 0;
        const NVSDK_NGX_Result presetResult =
            evaluateParams->Get("DLSSNR.Hint.Render.Preset", &preset);
        LOG_DEBUG("DLSS-NR readback DLSSNR.Hint.Render.Preset -> {} (result 0x{:X}, we wrote {})", preset,
                 (uint32_t) presetResult, cfg.DlssNrPreset.value_or_default());

        LOG_DEBUG("DLSS-NR wrote intensity {}, local structure {}, local tone {}, skin {}, style {}",
                 cfg.DlssNrIntensity.value_or_default(), cfg.DlssNrLocalStructure.value_or_default(),
                 cfg.DlssNrLocalTone.value_or_default(), cfg.DlssNrSkinStructure.value_or_default(),
                 cfg.DlssNrStyle.value_or_default());
    }

    if (result == NVSDK_NGX_Result_Success && secondAccepted)
    {

        // Resolve takes the difference between what the model returned and what it was shown, and adds
        // that back to the frame. At strength zero the result is what the upscaler produced, exactly, and
        // anything the model left alone is untouched rather than round-tripped through the curve.
        DlssNrConstants resolveParams {};
        resolveParams.Mode = DlssNrMode_Resolve;
        resolveParams.WhitePoint = whitePoint;
        resolveParams.Width = width;
        resolveParams.Height = height;
        resolveParams.TransferStrength = cfg.DlssNrTransferStrength.value_or_default();
        resolveParams.ColourStrength = cfg.DlssNrColourStrength.value_or_default();
        resolveParams.DebugView = cfg.DlssNrDebugView.value_or_default();
        resolveParams.MaxRatio = cfg.DlssNrMaxRatio.value_or_default();
        resolveParams.Passthrough = isHdrBuffer ? 0u : 1u;
        ApplyNrCompareParams(resolveParams, cfg, resolvedEye, fovea, fullPreWidth);

        Barrier(cmdList, finalModelOutput, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"pre-SR-model-output-ready");

        ID3D12Resource* resolveTarget = directTarget ? target : nr.resolveCopy;
        if (directTarget)
            Barrier(cmdList, target, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"pre-SR-resolve-target-write");
        bool resolved{};
        {
            DredScope stage(cmdList, L"OFXR-BRIDGE V449 DLSS-NR pre-SR resolve");
            resolved=nr.compose->Dispatch(cmdList, resolveParams, modelInput, finalModelOutput, nr.hdrCopy, motionIn,
                                autoExposure?nr.exposure:nullptr, resolveTarget, nullptr);
        }
        Barrier(cmdList, finalModelOutput, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"pre-SR-model-output-restore");

        if(!resolved){
            if(directTarget)Barrier(cmdList,target,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,L"NR failed resolve restore");
            FailNrStage("pre-SR resolve",sourceHandleId);device->Release();return;
        }
        if (directTarget)
        {
            Barrier(cmdList, target, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"pre-SR-resolve-target-ready");
        }
        else
        {
            ID3D12Resource* copySrc = nr.resolveCopy;
            if (fovea.active && nr.foveaFeatherCopy != nullptr) {
                Barrier(cmdList, nr.resolveCopy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"pre-SR-fovea-feather-src");
                DlssNrConstants fp{};
                fp.Mode = DlssNrMode_FoveatedFeather;
                fp.Width = width;
                fp.Height = height;
                fp.TransferStrength = fovea.featherU;
                fp.ColourStrength = fovea.featherV;
                fp.DebugView = fovea.elliptical ? 1u : 0u;
                fp.Passthrough = cfg.DlssNrFoveatedDebugBox.value_or_default() ? 1u : 0u;
                const bool feathered = nr.compose->Dispatch(cmdList, fp, nr.resolveCopy, nullptr, nr.hdrCopy,
                    nullptr, nullptr, nr.foveaFeatherCopy, nullptr);
                Barrier(cmdList, nr.resolveCopy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"pre-SR-fovea-feather-src-restore");
                if (feathered) copySrc = nr.foveaFeatherCopy;
            }
            Barrier(cmdList, copySrc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                    D3D12_RESOURCE_STATE_COPY_SOURCE, L"pre-SR-resolve-copy-source");
            Barrier(cmdList, target, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                    D3D12_RESOURCE_STATE_COPY_DEST, L"pre-SR-resolve-copy-target");
            D3D12_TEXTURE_COPY_LOCATION src {};
            src.pResource = copySrc;
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_TEXTURE_COPY_LOCATION dst {};
            dst.pResource = target;
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            const D3D12_BOX rect {0, 0, 0, width, height, 1};
            cmdList->CopyTextureRegion(&dst, colorX, colorY, 0, &src, &rect);
            Barrier(cmdList, target, D3D12_RESOURCE_STATE_COPY_DEST,
                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"pre-SR-resolve-copy-target-restore");
            Barrier(cmdList, copySrc, D3D12_RESOURCE_STATE_COPY_SOURCE,
                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"pre-SR-resolve-copy-source-restore");
        }

        ++g_successfulEvaluations;MarkSuccessfulNrEvaluation();
        NrCaptureImage(nr.captureSerial,sourceHandleId,"nr_resolved_color",device,cmdList,target,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,colorX,colorY,width,height);
        ++nr.resolvedFrames;
        if(NrFlightTrace::Enabled() && (nr.resolvedFrames<=4 || nr.resolvedFrames%128==0))
            LOG_INFO("NR_VIEW resolved handle={} eye={} count={} color={}x{} origin={},{} depth_origin={},{} motion_origin={},{} work={}x{} guides={}x{} second={} depth_array={} depth_slice=0",
                sourceHandleId,resolvedEye,nr.resolvedFrames,width,height,colorX,colorY,depthX,depthY,motionX,motionY,
                workWidth,workHeight,modelGuideWidth,modelGuideHeight,cfg.DlssNrSecondPass.value_or_default(),depthDesc.DepthOrArraySize);
        // Matched capture readbacks are mapped only after their native submissions retire.
        if (g_capture.isActive())
        {
            g_capture.record(cmdList, device, nr.colorCopy,
                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, target,
                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

            g_captureRetirements.push_back(CurrentRetirement());
        }
    }
    else if (result != NVSDK_NGX_Result_Success)
    {
        g_runtime.failed = true;
        g_runtime.reason = "the model refused to run";
        LOG_ERROR("DLSS-NR evaluate returned 0x{:X} ({}), disabling for this session", (uint32_t) result,
                  NgxResultName((unsigned int) result));
    }

    Barrier(cmdList, nr.hdrCopy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"pre-SR-hdr-restore");

    // Put any guide clones back where the next frame's copy expects to find them.
    if (nr.depthClone != nullptr)
        Barrier(cmdList, nr.depthClone, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_COPY_DEST, L"pre-SR-depth-clone-restore");

    if (nr.motionClone != nullptr)
        Barrier(cmdList, nr.motionClone, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_COPY_DEST, L"pre-SR-motion-clone-restore");

    if (reduced && nr.colorSmall != nullptr)
        Barrier(cmdList, nr.colorSmall, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"pre-SR-downsample-restore");

    // Leave the staging copy as the next frame expects to find it.
    Barrier(cmdList, nr.colorCopy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"pre-SR-color-restore");
    if(autoExposure)Barrier(cmdList,nr.exposure,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,L"NR HDR exposure reusable");

    device->Release();
}

void EvaluateAfterUpscale(unsigned int sourceHandleId, ID3D12GraphicsCommandList* cmdList,
                          const NVSDK_NGX_Parameter* params, ID3D12CommandQueue* timingQueue,
                          int explicitEye)
{
    std::lock_guard<std::mutex> nrLock(g_nrMutex);
    const NrConfiguration& cfg = *NrConfiguration::Instance();

    if (cfg.DlssNrInjectPoint.value_or_default() != 1u) return;

    if (!cfg.DlssNrEnabled.value_or_default())
    {
        ReportSkipOnce("it is switched off");
        return;
    }

    RetireInactiveStageHandlesLocked(false);
    NrRetirementScope retirementScope(sourceHandleId);

    if (g_runtime.failed || cmdList == nullptr || params == nullptr)
    {
        ReportSkipOnce(g_runtime.failed ? "it already failed this session"
                                        : "no command list or no parameter block");
        return;
    }

    NrPerHandle& nr = g_nrByHandle[sourceHandleId];
    CaptureSourceHistoryReset(nr, sourceHandleId, params);
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> submissionList;
    {
        submissionList = NrNativeCommandList(cmdList);
        if (!submissionList) { ReportSkipOnce("native command-list identity unavailable"); return; }
    }
    ID3D12Resource* target = GetResource(params, NVSDK_NGX_Parameter_Output, "DLSSD.Output");
    ID3D12Resource* depth = GetResource(params, NVSDK_NGX_Parameter_Depth, "DLSSD.Depth");
    ID3D12Resource* motion = GetResource(params, NVSDK_NGX_Parameter_MotionVectors, "DLSSD.MotionVectors");

    // Without all three there is nothing to run on. This is not a failure -- some evaluates legitimately
    // carry none of it -- so it stays quiet and tries again next frame.
    if (target == nullptr || depth == nullptr || motion == nullptr)
    {
        ReportSkipOnce(target == nullptr    ? "the parameters carried no output texture"
                       : depth == nullptr   ? "the parameters carried no depth"
                                            : "the parameters carried no motion vectors");
        return;
    }

    ID3D12Device* device = nullptr;

    if (FAILED(target->GetDevice(IID_PPV_ARGS(&device))) || device == nullptr)
    {
        ReportSkipOnce("the output texture belongs to no D3D12 device");
        return;
    }

    // The source handle is the temporal identity. Witcher VR evaluates two same-sized DLSS features
    // in strict left/right alternation; keying only on dimensions made both eyes share one NR history.
    if (g_nrRetirementSignalFailed.load(std::memory_order_acquire))
    {
        g_runtime.failed = true;
        g_runtime.reason = "the NR submission-retirement fence failed";
        LOG_ERROR("DLSS-NR unavailable: {}", g_runtime.reason);
        device->Release();
        return;
    }

    if (!RetirePreviousNrEvaluate(sourceHandleId))
    {
        nr.reset = true;
        device->Release();
        return;
    }

    BindNrDevice(nr,device);

    if (!DlssNr::CommandListStateTracker::instance().ensure_ready(submissionList.Get())) {
        device->Release();
        return;
    }

    DlssNr::CommandListStateTracker::RestoreSummary restoreSummary{};
    struct NrStateRestoreLogger {
        DlssNr::CommandListStateTracker::RestoreSummary& summary;
        ~NrStateRestoreLogger() {
            static std::atomic_uint logs{0};
            if (summary.restored && logs.fetch_add(1, std::memory_order_relaxed) < 4)
                LOG_INFO("DLSS-NR restored command-list state heaps={} compute_rs={} root_args={} graphics_rs={} pso={} hooks=0x{:X}",
                         summary.heaps, summary.compute_rs, summary.root_args,
                         summary.graphics_rs, summary.pso,
                         DlssNr::CommandListStateTracker::instance().hook_mask());
        }
    } nrStateRestoreLogger{restoreSummary};
    DlssNr::CommandListStateTracker::Scope commandListStateScope(cmdList, submissionList.Get(), &restoreSummary);

    const D3D12_RESOURCE_DESC desc = target->GetDesc();
    if(desc.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count!=1 || !desc.DepthOrArraySize) {
        FailNrStage("unsupported output surface",sourceHandleId);device->Release();return;
    }
    const auto originU = [&](const char* key) { unsigned int v{}; params->Get(key, &v); return v; };
    unsigned int declaredOutW{}, declaredOutH{};
    params->Get(NVSDK_NGX_Parameter_OutWidth, &declaredOutW);
    params->Get(NVSDK_NGX_Parameter_OutHeight, &declaredOutH);
    const auto outExtent = DlssNr::DeclaredOutputExtent(
        {declaredOutW, declaredOutH}, {static_cast<unsigned int>(desc.Width), desc.Height});
    const unsigned int outputX = originU(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_X);
    const unsigned int outputY = originU(NVSDK_NGX_Parameter_DLSS_Output_Subrect_Base_Y);
    const unsigned int fullOutWidth = outExtent.width;
    const unsigned int fullOutHeight = outExtent.height;
    if (!DlssNr::GuideFits({outputX, outputY, fullOutWidth, fullOutHeight}, desc.Width, desc.Height)) {
        device->Release();
        return;
    }
    unsigned int width = fullOutWidth;
    unsigned int height = fullOutHeight;

    // Depth and motion vectors are the upscaler's inputs and so are at render resolution, while colour
    // and output are at display resolution. The authoritative guide extent is the immutable DLSS render
    // subrect. Generic Width/Height live in the shared NGX parameter block and the NR forwarder rewrites
    // them to its native output contract, so reading those first made the second eye inherit 3072x3264
    // instead of Witcher VR's actual 1536x1632 guide extent.
    unsigned int guideWidth = 0;
    unsigned int guideHeight = 0;

    const bool hasRenderSubrect =
        params->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Width, &guideWidth) ==
            NVSDK_NGX_Result_Success &&
        params->Get(NVSDK_NGX_Parameter_DLSS_Render_Subrect_Dimensions_Height, &guideHeight) ==
            NVSDK_NGX_Result_Success &&
        guideWidth != 0 && guideHeight != 0;

    if (!hasRenderSubrect)
    {
        guideWidth = 0;
        guideHeight = 0;
        params->Get(NVSDK_NGX_Parameter_Width, &guideWidth);
        params->Get(NVSDK_NGX_Parameter_Height, &guideHeight);
    }

    if (guideWidth == 0 || guideHeight == 0)
    {
        guideWidth = width;
        guideHeight = height;
    }

    // The game states its depth convention in the flags it created its own feature with, so there is no
    // reason to assume one.
    unsigned int createFlags = 0;
    params->Get(NVSDK_NGX_Parameter_DLSS_Feature_Create_Flags, &createFlags);
    const bool gameSaysInverted = (createFlags & NVSDK_NGX_DLSS_Feature_Flags_DepthInverted) != 0;
    const bool gameSaysHdr = (createFlags & NVSDK_NGX_DLSS_Feature_Flags_IsHDR) != 0;
    const bool isHdrBuffer = gameSaysHdr && FormatCanHoldLinearHdr(desc.Format);

    const D3D12_RESOURCE_DESC depthDesc = depth->GetDesc();
    const D3D12_RESOURCE_DESC motionDesc = motion->GetDesc();
    const bool lowMotion = (createFlags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) != 0;
    DlssNr::NrFoveatedSubrectEyeInputs eyeInputs{};
    eyeInputs.outputX = outputX;
    eyeInputs.outputWidth = fullOutWidth;
    eyeInputs.outputHeight = fullOutHeight;
    eyeInputs.outputTextureWidth = static_cast<unsigned int>(desc.Width);
    eyeInputs.outputTextureHeight = desc.Height;
    eyeInputs.colorX = originU(NVSDK_NGX_Parameter_DLSS_Input_Color_Subrect_Base_X);
    eyeInputs.colorWidth = guideWidth;
    eyeInputs.colorHeight = guideHeight;
    if (ID3D12Resource* preColor = GetResource(params, NVSDK_NGX_Parameter_Color, "DLSSD.Color")) {
        const auto cDesc = preColor->GetDesc();
        eyeInputs.colorTextureWidth = static_cast<unsigned int>(cDesc.Width);
        eyeInputs.colorTextureHeight = cDesc.Height;
    }
    eyeInputs.depthX = originU(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X);
    eyeInputs.depthWidth = guideWidth;
    eyeInputs.depthHeight = guideHeight;
    eyeInputs.depthTextureWidth = static_cast<unsigned int>(depthDesc.Width);
    eyeInputs.depthTextureHeight = depthDesc.Height;
    eyeInputs.motionX = originU(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X);
    eyeInputs.motionWidth = lowMotion ? guideWidth : fullOutWidth;
    eyeInputs.motionHeight = lowMotion ? guideHeight : fullOutHeight;
    eyeInputs.motionTextureWidth = static_cast<unsigned int>(motionDesc.Width);
    eyeInputs.motionTextureHeight = motionDesc.Height;
    const int resolvedEye = ResolveNrHandleEye(
        nr, sourceHandleId, fullOutWidth, fullOutHeight, eyeInputs, explicitEye);
    const auto fovea = ComputeNrFoveatedCrop(nr, cfg, fullOutWidth, fullOutHeight, sourceHandleId, resolvedEye);
    const unsigned int foveaX = fovea.active ? fovea.x : 0u;
    const unsigned int foveaY = fovea.active ? fovea.y : 0u;
    const unsigned int outCopyX = outputX + foveaX;
    const unsigned int outCopyY = outputY + foveaY;
    if (fovea.active) {
        width = fovea.w;
        height = fovea.h;
    }
    const bool outputSubrect = (outputX != 0u || outputY != 0u ||
        fullOutWidth != static_cast<unsigned int>(desc.Width) || fullOutHeight != desc.Height);
    const bool stagedOutput = fovea.active || outputSubrect || desc.DepthOrArraySize!=1 ||
        (desc.Flags&D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) ||
        !(desc.Flags&D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    const std::array<unsigned int, 6> origins{
        outCopyX, outCopyY,
        eyeInputs.depthX, originU(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y),
        eyeInputs.motionX, originU(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y)};
    if (!nr.inputOriginsKnown || nr.inputOrigins != origins) {
        nr.reset = true;
        nr.inputOrigins = origins;
        nr.inputOriginsKnown = true;
    }

    nr.guideDepthInverted = gameSaysInverted;

    // And it states how its motion vectors are encoded. Inventing a resolution ratio here meant handing
    // the model vectors it could not interpret.
    float mvScaleX = 1.0f;
    float mvScaleY = 1.0f;

    if (params->Get(NVSDK_NGX_Parameter_MV_Scale_X, &mvScaleX) != NVSDK_NGX_Result_Success)
        mvScaleX = 1.0f;

    if (params->Get(NVSDK_NGX_Parameter_MV_Scale_Y, &mvScaleY) != NVSDK_NGX_Result_Success)
        mvScaleY = 1.0f;

    // Two factors, and both are needed. The game's own scale turns its vectors into render pixels --
    // Cyberpunk reports 1920 x 1080, so its vectors are normalised. The upscale ratio then carries
    // render pixels onto a display-resolution image. They coincide only at native resolution, which is
    // exactly where this was first tested.
    const float upscaleX = guideWidth != 0 ? (float) width / (float) guideWidth : 1.0f;
    const float upscaleY = guideHeight != 0 ? (float) height / (float) guideHeight : 1.0f;
    // The game's own encoding, times the resolution ratio.
    // The game's own encoding, and nothing else.
    //
    // Multiplying by the upscale ratio was reasoning, not measurement, and it was only ever exercised
    // at native resolution where the ratio is 1 and the mistake is invisible. Every resource already
    // carries its own subrect -- MVecSubrectWidth and Height say the motion texture is render sized --
    // so the model is told the size twice and scales for it twice. Vectors come out half again too
    // long and the model warps its history past where the surface actually went, which smears the
    // frame along the direction of motion.
    nr.guideMvScaleX = mvScaleX;
    nr.guideMvScaleY = mvScaleY;
    (void) upscaleX;
    (void) upscaleY;

    static bool reportedGuides = false;

    if (!reportedGuides)
    {
        reportedGuides = true;
        LOG_INFO("DLSS-NR guides: depth {}, motion vector scale {} x {} (the game says {} x {}, times "
                 "the {}x{} upscale ratio)",
                 nr.guideDepthInverted ? "inverted" : "not inverted", nr.guideMvScaleX,
                 nr.guideMvScaleY, mvScaleX, mvScaleY, upscaleX, upscaleY);
    }


    if (AnyPassNeedsNgx(cfg) && !EnsureForwarder())
    {
        g_runtime.failed = true;
        LOG_ERROR("DLSS-NR unavailable: {}", g_runtime.reason);
        device->Release();
        return;
    }

    // What the model works at. The frame and its edit stay full resolution; only the model's input and
    // answer shrink, and the resolve enlarges the answer while compositing.
    float workScale = cfg.DlssNrWorkingScale.value_or_default();
    workScale = workScale < 0.25f ? 0.25f : (workScale > 1.0f ? 1.0f : workScale);
    const auto workWidth = (unsigned int) (width * workScale + 0.5f);
    const auto workHeight = (unsigned int) (height * workScale + 0.5f);
    const bool reduced = workWidth != width || workHeight != height;

    ReleaseSurfacesIfFormatChanged(nr, desc.Format);

    const bool resolutionChanged = nr.width != width || nr.height != height ||
                                   nr.workWidth != workWidth || nr.workHeight != workHeight;

    // The model reads its tuning once, while the feature is built, so a changed setting only takes
    // effect when the feature is rebuilt. TuningMatchesFeature was written to notice that and then
    // never called, which is why every one of these controls appeared to do nothing until something
    // else -- a resolution change -- happened to force a rebuild by accident.
    const bool tuningChanged = ShouldRebuildForTuning(nr, cfg);

    if (nr.HasModel() && (resolutionChanged || tuningChanged))
    {
        // Parked rather than released: with frame generation the GPU can still be several frames
        // deep in work that references all of it.
        ParkNrFeature(nr.feature);
        ParkNrHost(nr.host);
        ParkNrParams(nr.params);
        ParkNrEvaluateParams(nr);
        ParkSecondPass(nr);

        // Only a resolution change invalidates the scratch textures. Tuning does not, and throwing
        // them away for it would mean a reallocation every time a slider moves.
        if (resolutionChanged)
        {
            ParkNrResource(nr.output);
            ParkNrResource(nr.colorCopy);
            ParkNrResource(nr.hdrCopy);
            ParkNrResource(nr.colorRegion);
            ParkNrResource(nr.resolveCopy);
            ParkNrResource(nr.foveaFeatherCopy);
            ParkNrResource(nr.colorSmall);
            ParkNrResource(nr.depthSmall);
            ParkNrResource(nr.motionSmall);
        }
    }

    if (nr.output == nullptr)
    {
        nr.output = CreateScratch(device, desc.Format, workWidth, workHeight);
        nr.colorCopy = CreateScratch(device, desc.Format, width, height);
        nr.hdrCopy = CreateScratch(device, desc.Format, width, height);
        nr.workWidth = workWidth;
        nr.workHeight = workHeight;
    }

    if (reduced && nr.colorSmall == nullptr)
        nr.colorSmall = CreateScratch(device, desc.Format, workWidth, workHeight);
    if(stagedOutput && !nr.colorRegion)nr.colorRegion=CreateScratch(device,desc.Format,width,height);
    if(stagedOutput && !nr.resolveCopy)nr.resolveCopy=CreateScratch(device,desc.Format,width,height);
    if(fovea.active && !nr.foveaFeatherCopy)nr.foveaFeatherCopy=CreateScratch(device,desc.Format,width,height);
    if((stagedOutput && (!nr.colorRegion || !nr.resolveCopy)) || (fovea.active && !nr.foveaFeatherCopy)){FailNrStage("output staging allocation",sourceHandleId);device->Release();return;}


    const unsigned int pass1Preset = cfg.DlssNrPreset.value_or_default();
    const bool pass1Hosted = xrfg::neural_hosted::is_hosted_preset(pass1Preset);
    if (!pass1Hosted && nr.output != nullptr && nr.colorCopy != nullptr && nr.hdrCopy != nullptr &&
        !EnsureHandleParams(nr, device))
    {
        g_runtime.failed = true;
        LOG_ERROR("DLSS-NR unavailable: {}", g_runtime.reason);
        device->Release();
        return;
    }

    if (!nr.HasModel() && nr.output != nullptr && nr.colorCopy != nullptr &&
        nr.hdrCopy != nullptr)
    {
        if (pass1Hosted)
        {
            std::string hostError;
            if (!CreateHostedFeature(nr, device, workWidth, workHeight, pass1Preset, hostError))
            {
                SetRuntimeFailure(std::move(hostError));
                LOG_ERROR("DLSS-NR hosted create failed: {}", g_runtime.reason);
                device->Release();
                return;
            }
            nr.width = width;
            nr.height = height;
            nr.reset = true;
            RecordBuiltTuning(nr, cfg);
            LOG_INFO("OFXR-BRIDGE DLSS-NR AFTER SR hosted handle {} model '{}' ({}) at {}x{} (work {}x{})",
                     sourceHandleId, xrfg::neural_hosted::preset_name(nr.builtPreset),
                     nr.builtPreset, width, height, workWidth, workHeight);
        }
        else
        {
            auto snippet = FindNgxModelDll(g_dllDir, Util::ExePath().remove_filename());

            if (!snippet.has_value())
            {
                g_runtime.failed = true;
                g_runtime.reason = "nvngx_dlssnr.dll was not found in %LOCALAPPDATA%\\ofxr-bridge, OFXR\\ofxr, or the game folder";
                LOG_ERROR("DLSS-NR unavailable: {}", g_runtime.reason);
                device->Release();
                return;
            }

            // The stable ReShade route invokes NR natively: model input and output have the same
            // dimensions, even when NR has first reduced both with WorkingScale. UI correction
            // is disabled because this path supplies no separate UI layer, matching the tested add-on.
            constexpr unsigned int uiCorrection = 0;
            g_runtime.setContract(nr.params, workWidth, workHeight, workWidth, workHeight, createFlags,
                                  isHdrBuffer ? 1 : 0, uiCorrection);
            SetExtras(nr.params, cfg, nullptr, nullptr, 0, 0, 0, 0);
            MarkNrRecorded(sourceHandleId, submissionList.Get(), /*requireImmediateRetire=*/true);
            nr.feature = g_runtime.create(
                snippet->wstring().c_str(), NrApplicationDataPath().c_str(), device,
                cmdList, nr.params, workWidth, workHeight,
                (int) cfg.DlssNrPreset.value_or_default(), cfg.DlssNrIntensity.value_or_default(),
                (int) cfg.DlssNrStyle.value_or_default(), cfg.DlssNrLocalStructure.value_or_default(),
                cfg.DlssNrLocalTone.value_or_default(), cfg.DlssNrSkinStructure.value_or_default(),
                cfg.DlssNrAutoMask.value_or_default() ? 1 : 0, (int) uiCorrection);

            if (nr.feature == nullptr)
            {
                g_runtime.failed = true;
                g_runtime.reason = "the model would not initialise";
                const auto initResult =
                    (unsigned int) (g_runtime.lastInit != nullptr ? *g_runtime.lastInit : 0);
                const auto createResult =
                    (unsigned int) (g_runtime.lastCreate != nullptr ? *g_runtime.lastCreate : 0);

                // Cast before formatting. These are ints, and "0x{:X}" on a negative int prints
                // 0x-452FFFFF, which no one can decode back to 0xBAD00001.
                LOG_ERROR("DLSS-NR create failed: init 0x{:X} ({}), create 0x{:X} ({})", initResult,
                          NgxResultName(initResult), createResult, NgxResultName(createResult));
                device->Release();
                return;
            }

            nr.width = width;
            nr.height = height;
            nr.reset = true;
            RecordBuiltTuning(nr, cfg);
            LogCreatePresetReadback(nr.params, nr.builtPreset);
            if (cfg.DlssNrSecondPass.value_or_default())
                static_cast<void>(PrepareSecondPass(nr, sourceHandleId, device, cmdList,
                    submissionList.Get(), desc.Format, workWidth, workHeight, createFlags, isHdrBuffer, cfg));
            LOG_INFO("OFXR-BRIDGE V449 DLSS-NR AFTER SR handle {} running at {}x{}, guides {}x{} (preset {}, intensity {}, style {})",
                     sourceHandleId, width, height, guideWidth, guideHeight, nr.builtPreset,
                     nr.builtIntensity, nr.builtStyle);
            LOG_INFO("DLSS-NR contract: input/output {}x{}, native scale 1, upscaling off, create flags "
                     "0x{:X}, HDR {}, pre-exposure 1, exposure scale 1, UI correction off",
                     workWidth, workHeight, createFlags, isHdrBuffer ? "on" : "off");

            // Feature creation owns this recording; evaluate begins after it actually retires.
            device->Release();
            return;
        }
    }

    if (!nr.HasModel())
    {
        device->Release();
        return;
    }

    if (cfg.DlssNrSecondPass.value_or_default() &&
        PrepareSecondPass(nr, sourceHandleId, device, cmdList, submissionList.Get(), desc.Format,
            workWidth, workHeight, createFlags, isHdrBuffer, cfg) != SecondPassPreparation::ready) {
        device->Release();
        return;
    }

    // The upscaler has just written this, so it is a UAV. The model needs it readable.
    // Whether the buffer the upscaler just wrote is linear HDR or an already tone-mapped picture is not
    // something to assume: the game says so, in the flags it created its own DLSS feature with. Running
    // the colour transform over a frame that has already been through a tonemapper is pure damage, and
    // skipping it on one that has not leaves the model reading ordinary values as enormously bright.
    static bool reportedHdr = false;

    if (!reportedHdr)
    {
        reportedHdr = true;
        LOG_INFO("DLSS-NR: the game's DLSS buffer is {} (create flags 0x{:X}), so the colour transform is {}",
                 isHdrBuffer ? "linear HDR" : "already tone-mapped", createFlags,
                 isHdrBuffer ? "on" : "off");
    }

    if (nr.compose == nullptr)
        nr.compose = std::make_shared<DlssNr_Dx12>("Neural Rendering", device);

    const bool haveCodec = nr.compose->IsInit();

    if (!haveCodec)
    {
        g_runtime.failed = true;
        g_runtime.reason = "the colour codec would not compile";
        LOG_ERROR("DLSS-NR unavailable: {}", g_runtime.reason);
        device->Release();
        return;
    }
    NrCodecRecording codecRecording(nr.compose);

    // What the upscaler produces is linear HDR with an open-ended range; the model was trained on
    // finished, sRGB-encoded frames. The white point is what maps one to the other, and it is a property
    // of the game's exposure rather than a number worth asking anyone to guess: measured means of 0.065,
    // 1.8 and 185 have all been seen in this one game.
    ++g_frames;
    TickNrRetired();
    CheckCaptureTrigger();

    if (CaptureRetired())
    {
        g_captureRetirements.clear();
        const auto captureDir = Util::DllPath().remove_filename() / "dlssnr-capture";
        const auto written = g_capture.write(captureDir);

        if (!written.empty())
            LOG_INFO("DLSS-NR wrote matched before/after frames to {}", written);
    }

    // Paper white, and nothing else. The frame is divided by this and encoded, and the soft knee
    // above 0.75 takes whatever is left over.
    //
    // It used to be divided by a white point measured from the frame -- around 3 in Cyberpunk -- which
    // was right for the old composition, where the encode had to be inverted and highlights therefore
    // had to survive it. Under the composition this now uses it is actively wrong twice over: the
    // model is handed a picture three times darker than it should see, and the highlight branch is
    // defeated. That branch hands back `originalLuma - proxyLuma`, the headroom the proxy could not
    // represent -- it exists precisely because the proxy is meant to clip. Normalising the highlights
    // away first leaves it nothing to give back.
    const float whitePoint = cfg.DlssNrWhitePointScale.value_or_default();

    DlssNrConstants encodeParams {};
    encodeParams.Mode = DlssNrMode_Encode;
    // A frame that is already display-referred is handed over untouched: the encode becomes a copy and
    // the resolve adds the model's edit back at full scale.
    encodeParams.Passthrough = isHdrBuffer ? 0u : 1u;
    encodeParams.WhitePoint = whitePoint;
    // Match only takes effect once a fit exists; until then the table is empty and the shader would
    // read a curve of zeros, so it falls back to the plain proxy.
    encodeParams.Width = width;
    encodeParams.Height = height;

    MarkNrRecorded(sourceHandleId, submissionList.Get());
    nr.captureSerial=xrfg::two_frame_capture_claim_nr(sourceHandleId);nr.captureBeforeSr=false;
    NrCaptureImage(nr.captureSerial,sourceHandleId,"nr_source_color",device,cmdList,target,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12Resource* encodeSource=target;
    if(stagedOutput) {
        Barrier(cmdList,target,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE,L"NR output source copy",0);
        Barrier(cmdList,nr.colorRegion,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_DEST,L"NR output staging write");
        D3D12_TEXTURE_COPY_LOCATION from{},to{};from.pResource=target;to.pResource=nr.colorRegion;
        from.Type=to.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        if (fovea.active || outputSubrect) {
            const D3D12_BOX box{outCopyX, outCopyY, 0, outCopyX + width, outCopyY + height, 1};
            cmdList->CopyTextureRegion(&to,0,0,0,&from,&box);
        } else {
            cmdList->CopyTextureRegion(&to,0,0,0,&from,nullptr);
        }
        Barrier(cmdList,target,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,L"NR output source restore",0);
        Barrier(cmdList,nr.colorRegion,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,L"NR output staging ready");
        encodeSource=nr.colorRegion;
    } else Barrier(cmdList,target,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,L"post-SR-encode-source-ready");
    float autoExposureMin = 1.0f;
    const bool autoExposure = ShouldUseAutoExposure(cfg, isHdrBuffer, desc.Format, autoExposureMin);
    bool encoded=PrepareNrExposure(nr,sourceHandleId,device,cmdList,encodeSource,autoExposure,autoExposureMin);
    if(encoded) {
        DredScope stage(cmdList, L"OFXR standalone NR post-SR encode");
        encoded=nr.compose->Dispatch(cmdList, encodeParams, encodeSource, nullptr, nullptr, nullptr, autoExposure?nr.exposure:nullptr,
                            nr.colorCopy, nr.hdrCopy);
    }
    if(stagedOutput)Barrier(cmdList,nr.colorRegion,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,L"NR output staging reusable");
    else Barrier(cmdList,target,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,L"post-SR-encode-source-restore");
    if(!encoded){FailNrStage("post-SR colour encode",sourceHandleId);device->Release();return;}
    // The transitions double as the wait for the encode's writes.
    Barrier(cmdList, nr.colorCopy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"post-SR-encode-color-ready");
    Barrier(cmdList, nr.hdrCopy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"post-SR-encode-hdr-ready");

    // Below full resolution the model is shown a filtered shrink of the proxy; the edit it returns is
    // enlarged during the resolve while the frame underneath stays full size and untouched.
    NrCaptureImage(nr.captureSerial,sourceHandleId,"nr_encoded_color",device,cmdList,nr.colorCopy,
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    ID3D12Resource* modelInput = nr.colorCopy;

    if (reduced && nr.colorSmall != nullptr)
    {
        DlssNrConstants down {};
        down.Mode = DlssNrMode_Downsample;
        down.Width = workWidth;
        down.Height = workHeight;
        {
            DredScope stage(cmdList, L"OFXR-BRIDGE V449 DLSS-NR post-SR downsample");
            if(!nr.compose->Dispatch(cmdList, down, modelInput, nullptr, nullptr, nullptr, nullptr,
                                nr.colorSmall, nullptr)){FailNrStage("model input downsample",sourceHandleId);device->Release();return;}
        }
        Barrier(cmdList, nr.colorSmall, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"post-SR-downsample-ready");
        modelInput = nr.colorSmall;
    }

    ID3D12Resource* depthIn = PrivateNrGuide(device, cmdList, depth, &nr.depthClone, nr.reset);
    ID3D12Resource* motionIn = PrivateNrGuide(device, cmdList, motion, &nr.motionClone, nr.reset);

    if (depthIn == nullptr || motionIn == nullptr)
    {
        g_runtime.failed = true;
        g_runtime.reason = "the game's depth or motion vectors could not be made readable";
        LOG_ERROR("DLSS-NR unavailable: {}", g_runtime.reason);
        device->Release();
        return;
    }

    MatchedNrGuides matchedGuides;
    unsigned modelGuideWidth{},modelGuideHeight{};float modelScaleX{},modelScaleY{};
    DlssNr::GuideRegion afterFoveaDepth{}, afterFoveaMotion{};
    if (fovea.active) {
        const auto getU = [&](const char* k){ unsigned v{}; params->Get(k, &v); return v; };
        const bool lowM = (createFlags & NVSDK_NGX_DLSS_Feature_Flags_MVLowRes) != 0;
        const unsigned refMw = lowM ? guideWidth : fullOutWidth;
        const unsigned refMh = lowM ? guideHeight : fullOutHeight;
        const unsigned dxBase = getU(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_X);
        const unsigned dyBase = getU(NVSDK_NGX_Parameter_DLSS_Input_Depth_Subrect_Base_Y);
        const unsigned mxBase = getU(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_X);
        const unsigned myBase = getU(NVSDK_NGX_Parameter_DLSS_Input_MV_SubrectBase_Y);
        const unsigned dxOff = static_cast<unsigned>(std::lround(static_cast<double>(foveaX) * guideWidth / fullOutWidth));
        const unsigned dyOff = static_cast<unsigned>(std::lround(static_cast<double>(foveaY) * guideHeight / fullOutHeight));
        const unsigned dwCrop = std::max(1u, static_cast<unsigned>(std::lround(static_cast<double>(width) * guideWidth / fullOutWidth)));
        const unsigned dhCrop = std::max(1u, static_cast<unsigned>(std::lround(static_cast<double>(height) * guideHeight / fullOutHeight)));
        const unsigned mxOff = static_cast<unsigned>(std::lround(static_cast<double>(foveaX) * refMw / fullOutWidth));
        const unsigned myOff = static_cast<unsigned>(std::lround(static_cast<double>(foveaY) * refMh / fullOutHeight));
        const unsigned mwCrop = std::max(1u, static_cast<unsigned>(std::lround(static_cast<double>(width) * refMw / fullOutWidth)));
        const unsigned mhCrop = std::max(1u, static_cast<unsigned>(std::lround(static_cast<double>(height) * refMh / fullOutHeight)));
        afterFoveaDepth = {dxBase + dxOff, dyBase + dyOff, dwCrop, dhCrop};
        afterFoveaMotion = {mxBase + mxOff, myBase + myOff, mwCrop, mhCrop};
    }
    if(!MatchPrivateNrGuides(nr,device,cmdList,params,guideWidth,guideHeight,fullOutWidth,fullOutHeight,
        workWidth,workHeight,createFlags,reduced,depthIn,motionIn,modelGuideWidth,modelGuideHeight,
        modelScaleX,modelScaleY,matchedGuides,
        fovea.active ? &afterFoveaDepth : nullptr, fovea.active ? &afterFoveaMotion : nullptr,
        nr.host != nullptr)) {
        g_runtime.reason="the private NR guide regions could not be matched";
        if(NrFlightTrace::Enabled())LOG_INFO("NR_VIEW guide refusal handle={} render={}x{} work={}x{}",sourceHandleId,guideWidth,guideHeight,workWidth,workHeight);
        device->Release();return;
    }

    NVSDK_NGX_Parameter* evaluateParams = nullptr;
    if (nr.host == nullptr)
    {
        evaluateParams = EvaluateParamsForCommandList(nr, cmdList, device);
        if (evaluateParams == nullptr)
        {
            g_runtime.failed = true;
            LOG_ERROR("DLSS-NR unavailable: {}", g_runtime.reason);
            device->Release();
            return;
        }

        g_runtime.setContract(evaluateParams, workWidth, workHeight, workWidth, workHeight, createFlags,
                              isHdrBuffer ? 1 : 0, 0);
        SetExtras(evaluateParams, cfg, nullptr, nullptr, 0, 0, 0, 0);
    }

    int result = 0;
    std::string hostedEvalError;
    {
        if (NrFlightTrace::RecordingEnabled()) {
        wchar_t modelReceipt[256] {};
        swprintf_s(modelReceipt, L"NR_MODEL handle=%u feature=%p params=%p color=%p depth=%p motion=%p output=%p reset=%u source=%u",
                   sourceHandleId, nr.host ? static_cast<void*>(nr.host.get()) : nr.feature, evaluateParams, modelInput, depthIn, motionIn, nr.output,
                   nr.reset ? 1u : 0u, nr.sourceReset ? 1u : 0u);
        NrFlightTrace::Write("NR_MODEL", cmdList, modelReceipt);
        }
        DredScope stage(cmdList, L"OFXR-BRIDGE V449 DLSS-NR post-SR model");
        result = EvaluateNrCaptured(nr.captureSerial,sourceHandleId,nr.captureBeforeSr,1,cfg,device,isHdrBuffer,
            cmdList, nr, evaluateParams, modelInput, depthIn, motionIn, nr.output,
            workWidth, workHeight, modelGuideWidth, modelGuideHeight, nr.guideDepthInverted ? 1 : 0,
            nr.reset ? 1 : 0, nr.builtIntensity,
            (int) nr.builtStyle, nr.builtLocalStructure,
            nr.builtLocalTone, nr.builtSkinStructure,
            nr.builtAutoMask ? 1 : 0, modelScaleX, modelScaleY, &hostedEvalError);
    }
    if (result != NVSDK_NGX_Result_Success && !hostedEvalError.empty())
        SetRuntimeFailure(std::move(hostedEvalError));


    bool secondAccepted = !cfg.DlssNrSecondPass.value_or_default();
    ID3D12Resource* finalModelOutput = nr.output;
    if (result == NVSDK_NGX_Result_Success && cfg.DlssNrSecondPass.value_or_default()) {
        secondAccepted = EvaluateSecondPass(nr, sourceHandleId, device, cmdList, depthIn, motionIn,
            workWidth, workHeight, modelGuideWidth, modelGuideHeight, createFlags, isHdrBuffer,
            modelScaleX, modelScaleY, cfg);
        if (secondAccepted) finalModelOutput = nr.second->output;
    }
    nr.reset = false;

    // Once, a few seconds in, so it lands after the values have been written at least once.
    static bool tuningReported = false;

    if (!tuningReported && g_frames > 240 && evaluateParams != nullptr)
    {
        tuningReported = true;

        // At INFO, because whether the model actually took a value is the only way to tell a
        // control that does nothing from one that is not being written.
        auto report = [evaluateParams](const char* name, float wrote)
        {
            float value = 0.0f;
            const NVSDK_NGX_Result r = evaluateParams->Get(name, &value);
            LOG_INFO("DLSS-NR readback {} -> {} (we wrote {}, result 0x{:X})", name, value, wrote,
                     (uint32_t) r);
        };

        const NrConfiguration& rcfg = *NrConfiguration::Instance();
        report("DLSSNR.Intensity", rcfg.DlssNrIntensity.value_or_default());
        report("DLSSNR.LocalStructureStrength", rcfg.DlssNrLocalStructure.value_or_default());
        report("DLSSNR.LocalToneStrength", rcfg.DlssNrLocalTone.value_or_default());
        report("DLSSNR.SkinStructureStrength", rcfg.DlssNrSkinStructure.value_or_default());

        unsigned int style = 0;
        const NVSDK_NGX_Result styleResult =
            evaluateParams->Get("DLSSNR.Style", &style);
        LOG_DEBUG("DLSS-NR readback DLSSNR.Style -> {} (result 0x{:X})", style, (uint32_t) styleResult);

        // The preset is the last control whose arrival has never been checked, and three of them look
        // identical in play. Either it is not landing or the presets really are alike.
        unsigned int preset = 0;
        const NVSDK_NGX_Result presetResult =
            evaluateParams->Get("DLSSNR.Hint.Render.Preset", &preset);
        LOG_DEBUG("DLSS-NR readback DLSSNR.Hint.Render.Preset -> {} (result 0x{:X}, we wrote {})", preset,
                 (uint32_t) presetResult, cfg.DlssNrPreset.value_or_default());

        LOG_DEBUG("DLSS-NR wrote intensity {}, local structure {}, local tone {}, skin {}, style {}",
                 cfg.DlssNrIntensity.value_or_default(), cfg.DlssNrLocalStructure.value_or_default(),
                 cfg.DlssNrLocalTone.value_or_default(), cfg.DlssNrSkinStructure.value_or_default(),
                 cfg.DlssNrStyle.value_or_default());
    }

    if (result == NVSDK_NGX_Result_Success && secondAccepted)
    {

        // Resolve takes the difference between what the model returned and what it was shown, and adds
        // that back to the frame. At strength zero the result is what the upscaler produced, exactly, and
        // anything the model left alone is untouched rather than round-tripped through the curve.
        DlssNrConstants resolveParams {};
        resolveParams.Mode = DlssNrMode_Resolve;
        resolveParams.WhitePoint = whitePoint;
        resolveParams.Width = width;
        resolveParams.Height = height;
        resolveParams.TransferStrength = cfg.DlssNrTransferStrength.value_or_default();
        resolveParams.ColourStrength = cfg.DlssNrColourStrength.value_or_default();
        resolveParams.DebugView = cfg.DlssNrDebugView.value_or_default();
        resolveParams.MaxRatio = cfg.DlssNrMaxRatio.value_or_default();
        resolveParams.Passthrough = isHdrBuffer ? 0u : 1u;
        ApplyNrCompareParams(resolveParams, cfg, resolvedEye, fovea, fullOutWidth);

        Barrier(cmdList, finalModelOutput, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"post-SR-model-output-ready");
        bool resolved{};
        {
            DredScope stage(cmdList, L"OFXR-BRIDGE V449 DLSS-NR post-SR resolve");
            resolved=nr.compose->Dispatch(cmdList, resolveParams, modelInput, finalModelOutput, nr.hdrCopy, motionIn,
                                autoExposure?nr.exposure:nullptr, stagedOutput?nr.resolveCopy:target, nullptr);
        }
        Barrier(cmdList, finalModelOutput, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"post-SR-model-output-restore");

        if(!resolved){FailNrStage("post-SR resolve",sourceHandleId);device->Release();return;}
        if(stagedOutput) {
            ID3D12Resource* copySrc = nr.resolveCopy;
            if (fovea.active && nr.foveaFeatherCopy != nullptr) {
                Barrier(cmdList, nr.resolveCopy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"post-SR-fovea-feather-src");
                DlssNrConstants fp{};
                fp.Mode = DlssNrMode_FoveatedFeather;
                fp.Width = width;
                fp.Height = height;
                fp.TransferStrength = fovea.featherU;
                fp.ColourStrength = fovea.featherV;
                fp.DebugView = fovea.elliptical ? 1u : 0u;
                fp.Passthrough = cfg.DlssNrFoveatedDebugBox.value_or_default() ? 1u : 0u;
                const bool feathered = nr.compose->Dispatch(cmdList, fp, nr.resolveCopy, nullptr, nr.hdrCopy,
                    nullptr, nullptr, nr.foveaFeatherCopy, nullptr);
                Barrier(cmdList, nr.resolveCopy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"post-SR-fovea-feather-src-restore");
                if (feathered) copySrc = nr.foveaFeatherCopy;
            }
            Barrier(cmdList,copySrc,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_SOURCE,L"NR output resolve copy");
            Barrier(cmdList,target,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COPY_DEST,L"NR output target copy",0);
            D3D12_TEXTURE_COPY_LOCATION from{},to{};from.pResource=copySrc;to.pResource=target;
            from.Type=to.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            if (fovea.active || outputSubrect) {
                const D3D12_BOX rect{0, 0, 0, width, height, 1};
                cmdList->CopyTextureRegion(&to, outCopyX, outCopyY, 0, &from, &rect);
            } else {
                cmdList->CopyTextureRegion(&to,0,0,0,&from,nullptr);
            }
            Barrier(cmdList,target,D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,L"NR output target restored",0);
            Barrier(cmdList,copySrc,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,L"NR output resolve reusable");
        }
        ++g_successfulEvaluations;MarkSuccessfulNrEvaluation();
        NrCaptureImage(nr.captureSerial,sourceHandleId,"nr_resolved_color",device,cmdList,target,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        // On-demand matched captures map only after all exact submission tokens retire.
        if (g_capture.isActive())
        {
            g_capture.record(cmdList, device, nr.colorCopy,
                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, target,
                             D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

            g_captureRetirements.push_back(CurrentRetirement());
        }
    }
    else if (result != NVSDK_NGX_Result_Success)
    {
        g_runtime.failed = true;
        g_runtime.reason = "the model refused to run";
        LOG_ERROR("DLSS-NR evaluate returned 0x{:X} ({}), disabling for this session", (uint32_t) result,
                  NgxResultName((unsigned int) result));
    }

    Barrier(cmdList, nr.hdrCopy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"post-SR-hdr-restore");

    // Put any guide clones back where the next frame's copy expects to find them.
    if (nr.depthClone != nullptr)
        Barrier(cmdList, nr.depthClone, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_COPY_DEST, L"post-SR-depth-clone-restore");

    if (nr.motionClone != nullptr)
        Barrier(cmdList, nr.motionClone, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_COPY_DEST, L"post-SR-motion-clone-restore");

    if (reduced && nr.colorSmall != nullptr)
        Barrier(cmdList, nr.colorSmall, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"post-SR-downsample-restore");

    // Leave the staging copy as the next frame expects to find it.
    Barrier(cmdList, nr.colorCopy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"post-SR-color-restore");
    if(autoExposure)Barrier(cmdList,nr.exposure,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_UNORDERED_ACCESS,L"NR HDR exposure reusable");

    device->Release();
}

bool EvaluatePostTonemap(const xrfg::neural_rendering::PostTonemapRequest& req)
{
    std::lock_guard<std::mutex> nrLock(g_nrMutex);
    const NrConfiguration& cfg = *NrConfiguration::Instance();
    if (!cfg.DlssNrEnabled.value_or_default() ||
        (cfg.DlssNrInjectPoint.value_or_default() != 2u &&
         !g_postTonemapFallbackActive.load(std::memory_order_acquire)))
        return false;
    if (g_runtime.failed || !req.device || !req.queue || !req.target)
        return false;
    if (g_nrRetirementSignalFailed.load(std::memory_order_acquire))
        return false;

    const bool hasExternalDepth = (req.depth != nullptr);
    const bool hasExternalMotion = (req.motion != nullptr);
    const bool hasExternalGuides = hasExternalDepth && hasExternalMotion;
    const unsigned int sourceHandleId = req.view_id ? req.view_id : 0xF0000001u;
    RetireInactiveStageHandlesLocked(true);
    NrRetirementScope retirementScope(sourceHandleId);

    if (!SameDeviceIdentity(req.device, req.target) ||
        (hasExternalDepth && !SameDeviceIdentity(req.device, req.depth)) ||
        (hasExternalMotion && !SameDeviceIdentity(req.device, req.motion))) {
        ReportSkipOnce("post-tonemap target or guides belong to a different D3D12 device");
        return false;
    }

    const D3D12_RESOURCE_DESC targetDesc = req.target->GetDesc();
    if (targetDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || targetDesc.SampleDesc.Count != 1 ||
        targetDesc.DepthOrArraySize != 1 || targetDesc.Width < 256 || targetDesc.Height < 256) {
        return false;
    }

    D3D12_RESOURCE_DESC depthDesc{};
    D3D12_RESOURCE_DESC motionDesc{};
    unsigned int guideDepthW = 0, guideDepthH = 0, guideMotionW = 0, guideMotionH = 0;
    if (hasExternalDepth) {
        depthDesc = req.depth->GetDesc();
        if (depthDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || depthDesc.SampleDesc.Count != 1 ||
            (depthDesc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0) {
            return false;
        }
        guideDepthW = req.depth_width ? req.depth_width : static_cast<unsigned int>(depthDesc.Width);
        guideDepthH = req.depth_height ? req.depth_height : depthDesc.Height;
        if (!DlssNr::GuideFits({req.depth_x, req.depth_y, guideDepthW, guideDepthH}, depthDesc.Width, depthDesc.Height)) {
            return false;
        }
    }
    if (hasExternalMotion) {
        motionDesc = req.motion->GetDesc();
        if (motionDesc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || motionDesc.SampleDesc.Count != 1) {
            return false;
        }
        guideMotionW = req.motion_width ? req.motion_width : static_cast<unsigned int>(motionDesc.Width);
        guideMotionH = req.motion_height ? req.motion_height : motionDesc.Height;
        if (!DlssNr::GuideFits({req.motion_x, req.motion_y, guideMotionW, guideMotionH}, motionDesc.Width, motionDesc.Height)) {
            return false;
        }
    }

    const unsigned int texW = static_cast<unsigned int>(targetDesc.Width);
    const unsigned int texH = targetDesc.Height;
    const unsigned int targetX = req.target_x;
    const unsigned int targetY = req.target_y;
    const unsigned int fullW = req.target_width ? req.target_width : texW;
    const unsigned int fullH = req.target_height ? req.target_height : texH;
    if (fullW < 256u || fullH < 256u ||
        !DlssNr::GuideFits({targetX, targetY, fullW, fullH}, texW, texH)) {
        return false;
    }
    RetireMismatchedPostTonemapHandlesLocked(sourceHandleId);
    const bool targetSubrect = (targetX != 0u || targetY != 0u || fullW != texW || fullH != texH);

    NrPerHandle& nr = g_nrByHandle[sourceHandleId];
    BindNrDevice(nr, req.device);

    static const double qpcToUs = []() noexcept {
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        return freq.QuadPart > 0 ? (1000000.0 / static_cast<double>(freq.QuadPart)) : 0.0;
    }();
    auto qpcNow = []() noexcept -> std::int64_t {
        LARGE_INTEGER t{};
        QueryPerformanceCounter(&t);
        return t.QuadPart;
    };
    auto elapsedUs = [](std::int64_t start, std::int64_t end) noexcept -> std::uint64_t {
        return (end > start && qpcToUs > 0.0)
            ? static_cast<std::uint64_t>(static_cast<double>(end - start) * qpcToUs + 0.5)
            : 0u;
    };
    const std::int64_t tStart = qpcNow();

    auto& postSlot = nr.postSlots[nr.postSlotCursor];
    if (nr.postFence && postSlot.fenceValue != 0) {
        const std::uint64_t completed = nr.postFence->GetCompletedValue();
        if (completed == UINT64_MAX) {
            g_runtime.failed = true;
            g_runtime.reason = "NR device was removed while retiring post-tonemap work";
            return false;
        }
        if (completed < postSlot.fenceValue) {
            if (nr.postFenceEvent &&
                SUCCEEDED(nr.postFence->SetEventOnCompletion(postSlot.fenceValue, nr.postFenceEvent))) {
                if (WaitForSingleObject(nr.postFenceEvent, 100) != WAIT_OBJECT_0) {
                    static std::uint32_t postFenceTimeouts = 0;
                    if (++postFenceTimeouts <= 4 || postFenceTimeouts % 64 == 0) {
                        LOG_WARN("NR_POST_TONEMAP skip view={:X}: postFence wait timed out (count={})",
                                 sourceHandleId, postFenceTimeouts);
                    }
                    nr.reset = true;
                    return false;
                }
            } else {
                return false;
            }
        }
    }
    const std::int64_t tAfterFence = qpcNow();

    if (AnyPassNeedsNgx(cfg) && !EnsureForwarder()) {
        g_runtime.failed = true;
        LOG_ERROR("DLSS-NR post-tonemap unavailable: {}", g_runtime.reason);
        return false;
    }

    const DXGI_FORMAT scratchFormat = ScratchFormatForTarget(targetDesc.Format);
    const bool isHdrBuffer = FormatCanHoldLinearHdr(scratchFormat);
    const bool depthInverted = hasExternalDepth ? req.depth_inverted : false;
    const unsigned int createFlags = depthInverted ? NVSDK_NGX_DLSS_Feature_Flags_DepthInverted : 0u;
    nr.guideDepthInverted = depthInverted;
    if (req.reset) nr.reset = true;
    if (nr.usingSyntheticGuides != !hasExternalGuides) {
        nr.usingSyntheticGuides = !hasExternalGuides;
        nr.prevColorValid = false;
        nr.reset = true;
    }

    const auto fovea = ComputeNrFoveatedCrop(nr, cfg, fullW, fullH, sourceHandleId, req.physical_eye);
    const unsigned int foveaX = fovea.active ? fovea.x : 0u;
    const unsigned int foveaY = fovea.active ? fovea.y : 0u;
    const unsigned int copyX = targetX + foveaX;
    const unsigned int copyY = targetY + foveaY;
    const unsigned int width = fovea.active ? fovea.w : fullW;
    const unsigned int height = fovea.active ? fovea.h : fullH;
    const std::array<unsigned, 6> origins{copyX, copyY,
        hasExternalDepth ? req.depth_x : 0u, hasExternalDepth ? req.depth_y : 0u,
        hasExternalMotion ? req.motion_x : 0u, hasExternalMotion ? req.motion_y : 0u};
    if (!nr.inputOriginsKnown || nr.inputOrigins != origins) {
        nr.reset = true;
        nr.prevColorValid = false;
        nr.inputOrigins = origins;
        nr.inputOriginsKnown = true;
    }

    float workScale = cfg.DlssNrWorkingScale.value_or_default();
    workScale = std::clamp(workScale, 0.25f, 1.0f);
    const unsigned int workWidth = static_cast<unsigned int>(width * workScale + 0.5f);
    const unsigned int workHeight = static_cast<unsigned int>(height * workScale + 0.5f);
    const bool reduced = workWidth != width || workHeight != height;

    ReleaseSurfacesIfFormatChanged(nr, scratchFormat);

    const bool resolutionChanged = nr.width != width || nr.height != height ||
                                   nr.workWidth != workWidth || nr.workHeight != workHeight;
    const bool tuningChanged = ShouldRebuildForTuning(nr, cfg);
    if (nr.HasModel() && (resolutionChanged || tuningChanged)) {
        ParkNrFeature(nr.feature);
        ParkNrHost(nr.host);
        ParkNrParams(nr.params);
        ParkNrEvaluateParams(nr);
        ParkSecondPass(nr);
        if (resolutionChanged) {
            ParkNrResource(nr.output);
            ParkNrResource(nr.colorCopy);
            ParkNrResource(nr.hdrCopy);
            ParkNrResource(nr.colorRegion);
            ParkNrResource(nr.resolveCopy);
            ParkNrResource(nr.foveaFeatherCopy);
            ParkNrResource(nr.colorSmall);
            ParkNrResource(nr.depthSmall);
            ParkNrResource(nr.motionSmall);
            ParkNrResource(nr.prevColor);
            ParkNrResource(nr.flowCoarse);
            nr.prevColorValid = false;
        }
    }

    unsigned int flowW = std::max(32u, (workWidth + 3u) / 4u);
    unsigned int flowH = std::max(32u, (workHeight + 3u) / 4u);
    constexpr unsigned int kMaxFlowDim = 320u;
    const unsigned int flowMax = std::max(flowW, flowH);
    if (flowMax > kMaxFlowDim) {
        flowW = std::max(32u, static_cast<unsigned int>(
            (static_cast<std::uint64_t>(flowW) * kMaxFlowDim + flowMax / 2u) / flowMax));
        flowH = std::max(32u, static_cast<unsigned int>(
            (static_cast<std::uint64_t>(flowH) * kMaxFlowDim + flowMax / 2u) / flowMax));
    }
    const bool directTargetRead = !fovea.active && !targetSubrect && !isHdrBuffer &&
        (reduced || targetDesc.Format == scratchFormat) &&
        (targetDesc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0;
    const bool directGuides = hasExternalGuides && !fovea.active && !targetSubrect && !reduced &&
        req.depth_x == 0 && req.depth_y == 0 && req.motion_x == 0 && req.motion_y == 0 &&
        guideDepthW == workWidth && guideDepthH == workHeight &&
        guideMotionW == workWidth && guideMotionH == workHeight &&
        depthDesc.Width == workWidth && depthDesc.Height == workHeight &&
        motionDesc.Width == workWidth && motionDesc.Height == workHeight;
    const DXGI_FORMAT motionSmallFormat =
        (!hasExternalGuides ||
         motionDesc.Format == DXGI_FORMAT_R16G16_FLOAT || motionDesc.Format == DXGI_FORMAT_R16G16_TYPELESS ||
         motionDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT || motionDesc.Format == DXGI_FORMAT_R16G16B16A16_TYPELESS)
            ? DXGI_FORMAT_R16G16_FLOAT
            : DXGI_FORMAT_R32G32_FLOAT;
    if (nr.motionSmall && nr.motionSmall->GetDesc().Format != motionSmallFormat)
        ParkNrResource(nr.motionSmall);

    if (nr.output == nullptr) {
        nr.output = CreateScratch(req.device, scratchFormat, workWidth, workHeight);
        nr.workWidth = workWidth;
        nr.workHeight = workHeight;
    }
    if (isHdrBuffer && !nr.colorCopy) nr.colorCopy = CreateScratch(req.device, scratchFormat, width, height);
    if (isHdrBuffer && !nr.hdrCopy) nr.hdrCopy = CreateScratch(req.device, scratchFormat, width, height);
    if (reduced && !nr.colorSmall) nr.colorSmall = CreateScratch(req.device, scratchFormat, workWidth, workHeight);
    if (!directTargetRead && !nr.colorRegion) nr.colorRegion = CreateScratch(req.device, scratchFormat, width, height);
    if (!nr.resolveCopy) nr.resolveCopy = CreateScratch(req.device, scratchFormat, width, height);
    if (fovea.active && !nr.foveaFeatherCopy) nr.foveaFeatherCopy = CreateScratch(req.device, scratchFormat, width, height);
    if (!directGuides && !nr.depthSmall) nr.depthSmall = CreateScratch(req.device, DXGI_FORMAT_R32_FLOAT, workWidth, workHeight);
    if (!directGuides && !nr.motionSmall) nr.motionSmall = CreateScratch(req.device, motionSmallFormat, workWidth, workHeight);
    if (!hasExternalGuides && !nr.prevColor) {
        nr.prevColor = CreateScratch(req.device, scratchFormat, workWidth, workHeight);
        nr.prevColorValid = false;
    }
    if (!hasExternalGuides && !nr.flowCoarse) nr.flowCoarse = CreateScratch(req.device, DXGI_FORMAT_R16G16_FLOAT, flowW, flowH);
    if (!nr.output || (!directTargetRead && !nr.colorRegion) || !nr.resolveCopy ||
        (isHdrBuffer && (!nr.colorCopy || !nr.hdrCopy)) ||
        (!directGuides && (!nr.depthSmall || !nr.motionSmall)) || (reduced && !nr.colorSmall) ||
        (!hasExternalGuides && (!nr.prevColor || !nr.flowCoarse)) ||
        (fovea.active && !nr.foveaFeatherCopy)) {
        return false;
    }

    if (!postSlot.allocator && FAILED(req.device->CreateCommandAllocator(
            D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&postSlot.allocator))))
        return false;
    if (!postSlot.list) {
        if (FAILED(req.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                postSlot.allocator.Get(), nullptr, IID_PPV_ARGS(&postSlot.list))))
            return false;
        postSlot.list->Close();
    }
    if (!nr.postFence && FAILED(req.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&nr.postFence))))
        return false;
    if (!nr.postFenceEvent) {
        nr.postFenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!nr.postFenceEvent) return false;
    }

    if (FAILED(postSlot.allocator->Reset()) || FAILED(postSlot.list->Reset(postSlot.allocator.Get(), nullptr)))
        return false;
    ID3D12GraphicsCommandList* const cmdList = postSlot.list.Get();

    auto submitPostList = [&](bool markEvaluated) -> bool {
        if (FAILED(cmdList->Close())) return false;
        if (req.guide_fence && req.guide_fence_value) {
            if (FAILED(req.queue->Wait(req.guide_fence, req.guide_fence_value))) return false;
        }
        ID3D12CommandList* lists[] = { cmdList };
        req.queue->ExecuteCommandLists(1, lists);
        const std::uint64_t nextVal = ++nr.postFenceValue;
        if (FAILED(req.queue->Signal(nr.postFence.Get(), nextVal))) return false;
        postSlot.fenceValue = nextVal;
        nr.postSlotCursor = (nr.postSlotCursor + 1) % NrPerHandle::kPostTonemapSlots;
        {
            std::lock_guard<std::mutex> flightLock(g_nrFlightMutex);
            auto& flight = g_nrFlights[sourceHandleId];
            auto token = std::make_shared<NrRetirementToken>();
            token->awaitingSubmission = false;
            token->evaluated = markEvaluated;
            token->handle = sourceHandleId;
            token->list = cmdList;
            token->fence = nr.postFence;
            token->fenceValue = nextVal;
            flight.awaitingSubmission = false;
            flight.recordedList = cmdList;
            flight.fence = nr.postFence;
            flight.fenceValue = nextVal;
            flight.retirement = std::move(token);
        }
        if (markEvaluated) {
            g_nrLastSubmittedMs.store(GetTickCount64(), std::memory_order_release);
        }
        return true;
    };

    const unsigned int pass1Preset = cfg.DlssNrPreset.value_or_default();
    const bool pass1Hosted = xrfg::neural_hosted::is_hosted_preset(pass1Preset);
    if (!pass1Hosted && !EnsureHandleParams(nr, req.device)) {
        cmdList->Close();
        return false;
    }

    if (!nr.HasModel()) {
        if (pass1Hosted) {
            std::string hostError;
            if (!CreateHostedFeature(nr, req.device, workWidth, workHeight, pass1Preset, hostError)) {
                SetRuntimeFailure(std::move(hostError));
                LOG_ERROR("DLSS-NR post-tonemap hosted create failed: {}", g_runtime.reason);
                cmdList->Close();
                return false;
            }
            nr.width = width;
            nr.height = height;
            nr.reset = true;
            RecordBuiltTuning(nr, cfg);
            LOG_INFO("DLSS-NR POST-TONEMAP hosted view {:X} eye {} model '{}' ({}) at {}x{} (work {}x{}, fmt {}, HDR {})",
                     sourceHandleId, req.physical_eye, xrfg::neural_hosted::preset_name(nr.builtPreset),
                     nr.builtPreset, width, height, workWidth, workHeight, (int)targetDesc.Format,
                     isHdrBuffer ? "on" : "off");
        } else {
            auto snippet = FindNgxModelDll(g_dllDir, Util::ExePath().remove_filename());
            if (!snippet) {
                g_runtime.failed = true;
                g_runtime.reason = "nvngx_dlssnr.dll was not found in %LOCALAPPDATA%\\ofxr-bridge, OFXR\\ofxr, or the game folder";
                LOG_ERROR("DLSS-NR post-tonemap unavailable: {}", g_runtime.reason);
                cmdList->Close();
                return false;
            }
            constexpr unsigned int uiCorrection = 0;
            const auto pass1 = DesiredPassTuning(cfg, false);
            g_runtime.setContract(nr.params, workWidth, workHeight, workWidth, workHeight,
                                  createFlags, isHdrBuffer ? 1 : 0, uiCorrection);
            SetExtras(nr.params, cfg, nullptr, nullptr, 0, 0, 0, 0, pass1.globalTone);
            nr.feature = g_runtime.create(
                snippet->wstring().c_str(), NrApplicationDataPath().c_str(), req.device,
                cmdList, nr.params, workWidth, workHeight,
                (int)pass1.preset, pass1.intensity, (int)pass1.style,
                pass1.localStructure, pass1.localTone, pass1.skinStructure,
                pass1.autoMask ? 1 : 0, (int)uiCorrection);
            if (!nr.feature) {
                g_runtime.failed = true;
                g_runtime.reason = "the model would not initialise (post-tonemap)";
                LOG_ERROR("DLSS-NR post-tonemap create failed");
                cmdList->Close();
                return false;
            }
            nr.width = width;
            nr.height = height;
            nr.reset = true;
            RecordBuiltTuning(nr, cfg);
            LogCreatePresetReadback(nr.params, nr.builtPreset);
            if (cfg.DlssNrSecondPass.value_or_default()) {
                static_cast<void>(PrepareSecondPass(nr, sourceHandleId, req.device, cmdList, cmdList,
                    scratchFormat, workWidth, workHeight, createFlags, isHdrBuffer, cfg));
            }
            LOG_INFO("DLSS-NR POST-TONEMAP view {:X} eye {} running at {}x{} (full {}x{}, fmt {}, HDR {}, preset {}, intensity {}, style {})",
                     sourceHandleId, req.physical_eye, width, height, fullW, fullH, (int)targetDesc.Format,
                     isHdrBuffer ? "on" : "off", nr.builtPreset, nr.builtIntensity, nr.builtStyle);
            return submitPostList(false);
        }
    }

    if (cfg.DlssNrSecondPass.value_or_default()) {
        const auto sp = PrepareSecondPass(nr, sourceHandleId, req.device, cmdList, cmdList,
            scratchFormat, workWidth, workHeight, createFlags, isHdrBuffer, cfg);
        if (sp == SecondPassPreparation::created) return submitPostList(false);
        if (sp != SecondPassPreparation::ready) {
            cmdList->Close();
            return false;
        }
    }

    if (nr.compose == nullptr)
        nr.compose = std::make_shared<DlssNr_Dx12>("Neural Rendering", req.device);
    if (!nr.compose->IsInit()) {
        cmdList->Close();
        return false;
    }
    NrCodecRecording codecRecording(nr.compose);
    ++g_frames;
    TickNrRetired();
    const std::int64_t tAfterPrep = qpcNow();

    // 1. Copy the active eye region from the finished OpenXR swapchain into nr.colorRegion,
    // or sample req.target directly on full-frame SDR to avoid a full-frame copy-in.
    const bool targetNeedsSrvTransition = directTargetRead &&
        (req.target_state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) == 0;
    bool targetRestored = !directTargetRead;
    if (directTargetRead) {
        if (targetNeedsSrvTransition)
            Barrier(cmdList, req.target, req.target_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"post-tonemap direct source read");
    } else {
        Barrier(cmdList, req.target, req.target_state, D3D12_RESOURCE_STATE_COPY_SOURCE, L"post-tonemap source copy");
        Barrier(cmdList, nr.colorRegion, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST, L"post-tonemap staging write");
        {
            D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
            src.pResource = req.target; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            dst.pResource = nr.colorRegion; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            const D3D12_BOX box{copyX, copyY, 0, copyX + width, copyY + height, 1};
            cmdList->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        }
        Barrier(cmdList, req.target, D3D12_RESOURCE_STATE_COPY_SOURCE, req.target_state, L"post-tonemap source restore");
        Barrier(cmdList, nr.colorRegion, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"post-tonemap staging ready");
    }

    // 2. Encode linear HDR buffers; SDR/UNORM swapchains use nr.colorRegion (or req.target) directly
    // (skipping the passthrough Encode compute pass and saving 2 full-size textures/eye).
    float autoExposureMin = 1.0f;
    const bool autoExposure = ShouldUseAutoExposure(cfg, isHdrBuffer, scratchFormat, autoExposureMin);
    const float whitePoint = cfg.DlssNrWhitePointScale.value_or_default();
    ID3D12Resource* encodedColor = directTargetRead ? req.target : nr.colorRegion;
    ID3D12Resource* originalColor = directTargetRead ? req.target : nr.colorRegion;
    if (isHdrBuffer) {
        if (!PrepareNrExposure(nr, sourceHandleId, req.device, cmdList, nr.colorRegion, autoExposure, autoExposureMin)) {
            Barrier(cmdList, nr.colorRegion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"post-tonemap staging reusable");
            cmdList->Close();
            return false;
        }
        DlssNrConstants encodeParams{};
        encodeParams.Mode = DlssNrMode_Encode;
        encodeParams.Passthrough = 0u;
        encodeParams.WhitePoint = whitePoint;
        encodeParams.Width = width;
        encodeParams.Height = height;
        const bool encoded = nr.compose->Dispatch(cmdList, encodeParams, nr.colorRegion, nullptr, nullptr, nullptr,
            autoExposure ? nr.exposure : nullptr, nr.colorCopy, nr.hdrCopy);
        Barrier(cmdList, nr.colorRegion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"post-tonemap staging reusable");
        if (!encoded) {
            cmdList->Close();
            return false;
        }
        Barrier(cmdList, nr.colorCopy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"post-tonemap color ready");
        Barrier(cmdList, nr.hdrCopy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"post-tonemap hdr ready");
        encodedColor = nr.colorCopy;
        originalColor = nr.hdrCopy;
    }

    ID3D12Resource* modelInput = encodedColor;
    if (reduced && nr.colorSmall) {
        DlssNrConstants down{};
        down.Mode = DlssNrMode_Downsample;
        down.Width = workWidth;
        down.Height = workHeight;
        if (!nr.compose->Dispatch(cmdList, down, modelInput, nullptr, nullptr, nullptr, nullptr, nr.colorSmall, nullptr)) {
            cmdList->Close();
            return false;
        }
        Barrier(cmdList, nr.colorSmall, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"post-tonemap downsample ready");
        modelInput = nr.colorSmall;
    }

    // 3. Prepare depth and motion guides: use external DLSS guides when available,
    // or synthesize optical-flow motion (+ OpenXR depth if provided, else constant 0.5).
    const bool depthNeedsTransition = hasExternalDepth &&
        (req.depth_state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) == 0;
    const bool motionNeedsTransition = hasExternalMotion &&
        (req.motion_state & D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) == 0;
    ID3D12Resource* modelDepth = nr.depthSmall;
    ID3D12Resource* modelMotion = nr.motionSmall;
    float modelScaleX = hasExternalMotion ? req.mv_scale_x : 1.0f;
    float modelScaleY = hasExternalMotion ? req.mv_scale_y : 1.0f;
    if (!hasExternalGuides) {
        Barrier(cmdList, nr.prevColor, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"post-tonemap prevColor read");
        DlssNrConstants flowParams{};
        flowParams.Mode = DlssNrMode_SyntheticFlowCoarse;
        flowParams.Width = flowW;
        flowParams.Height = flowH;
        flowParams.GuideWidth = workWidth;
        flowParams.GuideHeight = workHeight;
        flowParams.Passthrough = (nr.prevColorValid && !nr.reset) ? 1u : 0u;
        const bool flowOk = nr.compose->Dispatch(cmdList, flowParams, modelInput, nr.prevColor, nullptr, nullptr, nullptr,
            nr.flowCoarse, nullptr);
        Barrier(cmdList, nr.prevColor, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"post-tonemap prevColor restore");
        if (!flowOk) {
            cmdList->Close();
            return false;
        }
        Barrier(cmdList, nr.flowCoarse, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"post-tonemap flowCoarse read");
        DlssNrConstants synthParams{};
        synthParams.Mode = DlssNrMode_SyntheticGuides;
        synthParams.Width = workWidth;
        synthParams.Height = workHeight;
        if (hasExternalDepth) {
            const unsigned int dxOff = static_cast<unsigned int>(std::lround(static_cast<double>(foveaX) * guideDepthW / fullW));
            const unsigned int dyOff = static_cast<unsigned int>(std::lround(static_cast<double>(foveaY) * guideDepthH / fullH));
            const unsigned int dwCrop = std::max(1u, static_cast<unsigned int>(std::lround(static_cast<double>(width) * guideDepthW / fullW)));
            const unsigned int dhCrop = std::max(1u, static_cast<unsigned int>(std::lround(static_cast<double>(height) * guideDepthH / fullH)));
            synthParams.Passthrough = 1u;
            synthParams.DepthX = req.depth_x + dxOff;
            synthParams.DepthY = req.depth_y + dyOff;
            synthParams.DepthWidth = std::min(dwCrop, static_cast<unsigned int>(depthDesc.Width) - synthParams.DepthX);
            synthParams.DepthHeight = std::min(dhCrop, depthDesc.Height - synthParams.DepthY);
            if (depthNeedsTransition)
                Barrier(cmdList, req.depth, req.depth_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"post-tonemap xr depth read");
        }
        const bool guidesOk = nr.compose->Dispatch(cmdList, synthParams, nr.flowCoarse,
            hasExternalDepth ? req.depth : nullptr, nullptr, nullptr, nullptr,
            nr.depthSmall, nr.motionSmall);
        if (hasExternalDepth && depthNeedsTransition)
            Barrier(cmdList, req.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, req.depth_state, L"post-tonemap xr depth restore");
        Barrier(cmdList, nr.flowCoarse, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"post-tonemap flowCoarse restore");
        if (!guidesOk) {
            cmdList->Close();
            return false;
        }
        Barrier(cmdList, nr.depthSmall, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"post-tonemap synth depth ready");
        Barrier(cmdList, nr.motionSmall, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"post-tonemap synth motion ready");

        // Snapshot current modelInput into nr.prevColor for the next frame's optical flow.
        const D3D12_RESOURCE_STATES modelInputReadState =
            (modelInput == req.target && !targetNeedsSrvTransition)
                ? req.target_state
                : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        Barrier(cmdList, modelInput, modelInputReadState, D3D12_RESOURCE_STATE_COPY_SOURCE, L"post-tonemap prevColor src");
        Barrier(cmdList, nr.prevColor, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST, L"post-tonemap prevColor dst");
        cmdList->CopyResource(nr.prevColor, modelInput);
        Barrier(cmdList, nr.prevColor, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"post-tonemap prevColor saved");
        Barrier(cmdList, modelInput, D3D12_RESOURCE_STATE_COPY_SOURCE, modelInputReadState, L"post-tonemap prevColor src restore");
        nr.prevColorValid = true;
        modelScaleX = 1.0f;
        modelScaleY = 1.0f;
    } else if (directGuides) {
        if (depthNeedsTransition)
            Barrier(cmdList, req.depth, req.depth_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"post-tonemap direct depth read");
        if (motionNeedsTransition)
            Barrier(cmdList, req.motion, req.motion_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"post-tonemap direct motion read");
        modelDepth = req.depth;
        modelMotion = req.motion;
    } else {
        const unsigned int dxOff = static_cast<unsigned int>(std::lround(static_cast<double>(foveaX) * guideDepthW / fullW));
        const unsigned int dyOff = static_cast<unsigned int>(std::lround(static_cast<double>(foveaY) * guideDepthH / fullH));
        const unsigned int dwCrop = std::max(1u, static_cast<unsigned int>(std::lround(static_cast<double>(width) * guideDepthW / fullW)));
        const unsigned int dhCrop = std::max(1u, static_cast<unsigned int>(std::lround(static_cast<double>(height) * guideDepthH / fullH)));
        const unsigned int mxOff = static_cast<unsigned int>(std::lround(static_cast<double>(foveaX) * guideMotionW / fullW));
        const unsigned int myOff = static_cast<unsigned int>(std::lround(static_cast<double>(foveaY) * guideMotionH / fullH));
        const unsigned int mwCrop = std::max(1u, static_cast<unsigned int>(std::lround(static_cast<double>(width) * guideMotionW / fullW)));
        const unsigned int mhCrop = std::max(1u, static_cast<unsigned int>(std::lround(static_cast<double>(height) * guideMotionH / fullH)));

        if (depthNeedsTransition)
            Barrier(cmdList, req.depth, req.depth_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"post-tonemap depth read");
        if (motionNeedsTransition)
            Barrier(cmdList, req.motion, req.motion_state, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"post-tonemap motion read");
        DlssNrConstants resizeGuides{};
        resizeGuides.Mode = DlssNrMode_ResizePrivateGuides;
        resizeGuides.Width = workWidth;
        resizeGuides.Height = workHeight;
        resizeGuides.DepthX = req.depth_x + dxOff;
        resizeGuides.DepthY = req.depth_y + dyOff;
        resizeGuides.DepthWidth = std::min(dwCrop, static_cast<unsigned int>(depthDesc.Width) - resizeGuides.DepthX);
        resizeGuides.DepthHeight = std::min(dhCrop, depthDesc.Height - resizeGuides.DepthY);
        resizeGuides.MotionX = req.motion_x + mxOff;
        resizeGuides.MotionY = req.motion_y + myOff;
        resizeGuides.MotionWidth = std::min(mwCrop, static_cast<unsigned int>(motionDesc.Width) - resizeGuides.MotionX);
        resizeGuides.MotionHeight = std::min(mhCrop, motionDesc.Height - resizeGuides.MotionY);
        const bool guidesOk = nr.compose->Dispatch(cmdList, resizeGuides, req.depth, req.motion, nullptr, nullptr, nullptr,
            nr.depthSmall, nr.motionSmall);
        if (depthNeedsTransition)
            Barrier(cmdList, req.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, req.depth_state, L"post-tonemap depth restore");
        if (motionNeedsTransition)
            Barrier(cmdList, req.motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, req.motion_state, L"post-tonemap motion restore");
        if (!guidesOk) {
            cmdList->Close();
            return false;
        }
        Barrier(cmdList, nr.depthSmall, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"post-tonemap small depth ready");
        Barrier(cmdList, nr.motionSmall, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"post-tonemap small motion ready");

        modelScaleX = DlssNr::GuideScale(req.mv_scale_x, workWidth, std::max(1u, resizeGuides.MotionWidth));
        modelScaleY = DlssNr::GuideScale(req.mv_scale_y, workHeight, std::max(1u, resizeGuides.MotionHeight));
    }
    const std::int64_t tAfterPre = qpcNow();

    NVSDK_NGX_Parameter* evaluateParams = nullptr;
    if (nr.host == nullptr) {
        evaluateParams = EvaluateParamsForCommandList(nr, cmdList, req.device);
        if (!evaluateParams) {
            cmdList->Close();
            return false;
        }
        g_runtime.setContract(evaluateParams, workWidth, workHeight, workWidth, workHeight, createFlags, isHdrBuffer ? 1 : 0, 0);
        SetExtras(evaluateParams, cfg, nullptr, nullptr, 0, 0, 0, 0, nr.builtGlobalTone);
    }

    std::string hostedEvalError;
    const int result = EvaluateNrCaptured(0, sourceHandleId, false, 1, cfg, req.device, isHdrBuffer,
        cmdList, nr, evaluateParams, modelInput, modelDepth, modelMotion, nr.output,
        workWidth, workHeight, workWidth, workHeight, depthInverted ? 1 : 0,
        nr.reset ? 1 : 0, nr.builtIntensity, (int)nr.builtStyle,
        nr.builtLocalStructure, nr.builtLocalTone, nr.builtSkinStructure,
        nr.builtAutoMask ? 1 : 0, modelScaleX, modelScaleY, &hostedEvalError);
    if (result != NVSDK_NGX_Result_Success && !hostedEvalError.empty())
        SetRuntimeFailure(std::move(hostedEvalError));
    const std::int64_t tAfterEval1 = qpcNow();

    bool secondAccepted = !cfg.DlssNrSecondPass.value_or_default();
    ID3D12Resource* finalModelOutput = nr.output;
    if (result == NVSDK_NGX_Result_Success && cfg.DlssNrSecondPass.value_or_default()) {
        secondAccepted = EvaluateSecondPass(nr, sourceHandleId, req.device, cmdList, modelDepth, modelMotion,
            workWidth, workHeight, workWidth, workHeight, createFlags, isHdrBuffer,
            modelScaleX, modelScaleY, cfg);
        if (secondAccepted) finalModelOutput = nr.second->output;
    }
    nr.reset = false;
    const std::int64_t tAfterEval2 = qpcNow();

    bool applied = false;
    if (result == NVSDK_NGX_Result_Success && secondAccepted) {
        DlssNrConstants resolveParams{};
        resolveParams.Mode = DlssNrMode_Resolve;
        resolveParams.WhitePoint = whitePoint;
        resolveParams.Width = width;
        resolveParams.Height = height;
        resolveParams.TransferStrength = cfg.DlssNrTransferStrength.value_or_default();
        resolveParams.ColourStrength = cfg.DlssNrColourStrength.value_or_default();
        resolveParams.DebugView = cfg.DlssNrDebugView.value_or_default();
        resolveParams.MaxRatio = cfg.DlssNrMaxRatio.value_or_default();
        resolveParams.Passthrough = isHdrBuffer ? 0u : 1u;
        ApplyNrCompareParams(resolveParams, cfg, req.physical_eye, fovea, fullW);

        Barrier(cmdList, finalModelOutput, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"post-tonemap model ready");
        const bool resolved = nr.compose->Dispatch(cmdList, resolveParams, modelInput, finalModelOutput, originalColor, modelMotion,
            autoExposure ? nr.exposure : nullptr, nr.resolveCopy, nullptr);
        Barrier(cmdList, finalModelOutput, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"post-tonemap model restore");

        if (resolved) {
            ID3D12Resource* copySrc = nr.resolveCopy;
            if (fovea.active && nr.foveaFeatherCopy) {
                Barrier(cmdList, nr.resolveCopy, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, L"post-tonemap feather src");
                DlssNrConstants fp{};
                fp.Mode = DlssNrMode_FoveatedFeather;
                fp.Width = width;
                fp.Height = height;
                fp.TransferStrength = fovea.featherU;
                fp.ColourStrength = fovea.featherV;
                fp.DebugView = fovea.elliptical ? 1u : 0u;
                fp.Passthrough = cfg.DlssNrFoveatedDebugBox.value_or_default() ? 1u : 0u;
                const bool feathered = nr.compose->Dispatch(cmdList, fp, nr.resolveCopy, nullptr, originalColor,
                    nullptr, nullptr, nr.foveaFeatherCopy, nullptr);
                Barrier(cmdList, nr.resolveCopy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"post-tonemap feather restore");
                if (feathered) copySrc = nr.foveaFeatherCopy;
            }

            // Preserve Luke Ross top-row color-origin barcode if full-frame copy touches it.
            const unsigned int skipTop = (req.preserve_top_rows > copyY) ? std::min(height, req.preserve_top_rows - copyY) : 0u;
            if (skipTop < height) {
                Barrier(cmdList, copySrc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE, L"post-tonemap copyback src");
                const D3D12_RESOURCE_STATES targetBeforeCopy = targetNeedsSrvTransition
                    ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                    : req.target_state;
                Barrier(cmdList, req.target, targetBeforeCopy, D3D12_RESOURCE_STATE_COPY_DEST, L"post-tonemap copyback dst");
                D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
                src.pResource = copySrc; src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                dst.pResource = req.target; dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                const D3D12_BOX rect{0, skipTop, 0, width, height, 1};
                cmdList->CopyTextureRegion(&dst, copyX, copyY + skipTop, 0, &src, &rect);
                Barrier(cmdList, req.target, D3D12_RESOURCE_STATE_COPY_DEST, req.target_state, L"post-tonemap copyback dst restore");
                targetRestored = true;
                Barrier(cmdList, copySrc, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"post-tonemap copyback src restore");
                applied = true;
                ++g_successfulEvaluations;
                ++nr.resolvedFrames;
            }
        }
    } else if (result != NVSDK_NGX_Result_Success) {
        g_runtime.failed = true;
        g_runtime.reason = "the model refused to run (post-tonemap)";
        LOG_ERROR("DLSS-NR post-tonemap evaluate returned 0x{:X} ({}), disabling for this session",
                  (uint32_t)result, NgxResultName((unsigned int)result));
    }

    if (directGuides) {
        if (depthNeedsTransition)
            Barrier(cmdList, req.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, req.depth_state, L"post-tonemap direct depth restore");
        if (motionNeedsTransition)
            Barrier(cmdList, req.motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, req.motion_state, L"post-tonemap direct motion restore");
    } else {
        Barrier(cmdList, nr.depthSmall, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"post-tonemap small depth restore");
        Barrier(cmdList, nr.motionSmall, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"post-tonemap small motion restore");
    }
    if (reduced && nr.colorSmall)
        Barrier(cmdList, nr.colorSmall, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"post-tonemap downsample restore");
    if (isHdrBuffer) {
        Barrier(cmdList, nr.hdrCopy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"post-tonemap hdr restore");
        Barrier(cmdList, nr.colorCopy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"post-tonemap color restore");
        if (autoExposure)
            Barrier(cmdList, nr.exposure, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"post-tonemap exposure restore");
    } else if (directTargetRead) {
        if (!targetRestored && targetNeedsSrvTransition)
            Barrier(cmdList, req.target, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, req.target_state, L"post-tonemap direct source restore");
    } else {
        Barrier(cmdList, nr.colorRegion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"post-tonemap staging reusable");
    }

    const std::int64_t tBeforeSubmit = qpcNow();
    const bool submitted = submitPostList(applied);
    const std::int64_t tAfterSubmit = qpcNow();
    if (applied && submitted) {
        ++nr.postCpu.samples;
        nr.postCpu.fenceUs += elapsedUs(tStart, tAfterFence);
        nr.postCpu.prepUs += elapsedUs(tAfterFence, tAfterPrep);
        nr.postCpu.preUs += elapsedUs(tAfterPrep, tAfterPre);
        nr.postCpu.eval1Us += elapsedUs(tAfterPre, tAfterEval1);
        nr.postCpu.eval2Us += elapsedUs(tAfterEval1, tAfterEval2);
        nr.postCpu.postUs += elapsedUs(tAfterEval2, tBeforeSubmit);
        nr.postCpu.submitUs += elapsedUs(tBeforeSubmit, tAfterSubmit);
        if (NrFlightTrace::Enabled() && (nr.resolvedFrames <= 4 || nr.resolvedFrames % 128 == 0)) {
            const std::uint64_t n = std::max<std::uint64_t>(1, nr.postCpu.samples);
            const std::uint64_t fUs = nr.postCpu.fenceUs / n;
            const std::uint64_t prUs = nr.postCpu.prepUs / n;
            const std::uint64_t pUs = nr.postCpu.preUs / n;
            const std::uint64_t e1Us = nr.postCpu.eval1Us / n;
            const std::uint64_t e2Us = nr.postCpu.eval2Us / n;
            const std::uint64_t poUs = nr.postCpu.postUs / n;
            const std::uint64_t sUs = nr.postCpu.submitUs / n;
            const std::uint64_t totUs = fUs + prUs + pUs + e1Us + e2Us + poUs + sUs;
            LOG_INFO("NR_POST_TONEMAP resolved view={:X} eye={} count={} crop={}x{} origin={},{} work={}x{} fmt={} hdr={} second={} fovea={} box={} guides={} cpu_us={}(fence={},prep={},pre={},eval1={},eval2={},post={},submit={}) bindings={}",
                     sourceHandleId, req.physical_eye, nr.resolvedFrames, width, height, copyX, copyY,
                     workWidth, workHeight, (int)targetDesc.Format, isHdrBuffer, cfg.DlssNrSecondPass.value_or_default(),
                     fovea.active ? 1 : 0, (fovea.active && cfg.DlssNrFoveatedDebugBox.value_or_default()) ? 1 : 0,
                     hasExternalGuides ? "dlss" : (hasExternalDepth ? "xr_depth+flow" : "flow"),
                     totUs, fUs, prUs, pUs, e1Us, e2Us, poUs, sUs, nr.compose->bindings_created());
            nr.postCpu = {};
        }
    }
    return submitted;
}


bool IsRunning()
{
    if (g_runtime.failed)
        return false;
    const auto last=g_nrLastSubmittedMs.load(std::memory_order_acquire),now=GetTickCount64();
    if(!last || now<last || now-last>=2000) return false;
    const bool second = NrConfiguration::Instance()->DlssNrSecondPass.value_or_default();
    if (second && std::any_of(g_nrByHandle.begin(), g_nrByHandle.end(),
            [](const auto& entry) { return entry.second.secondFailed; })) return false;
    return std::any_of(g_nrByHandle.begin(), g_nrByHandle.end(), [second](const auto& entry) {
        const auto& nr = entry.second;
        return nr.HasModel() && (!second || (nr.second && nr.second->HasModel() && nr.secondSucceeded));
    });
}

// Whether the file is there, not whether NR got as far as asking for it: NR
// waiting on its first frames, or failing earlier, says nothing about the file.
// Asked for every status, so looked up every two seconds (or immediately on
// preset/pass change), and it clears itself once the file is added.
bool ModelMissing() {
    static ULONGLONG next_check = 0;
    static bool missing = false;
    static uint32_t last_preset = UINT32_MAX;
    static uint32_t last_pass2_preset = UINT32_MAX;
    static bool last_second_pass = false;
    const auto& cfg = *NrConfiguration::Instance();
    const uint32_t preset = cfg.DlssNrPreset.value_or_default();
    const bool second = cfg.DlssNrSecondPass.value_or_default();
    const uint32_t pass2Preset = (second && cfg.DlssNrSecondPassCustom.value_or_default())
        ? cfg.DlssNrPass2Preset.value_or_default() : preset;
    const ULONGLONG now = GetTickCount64();
    if (now >= next_check || preset != last_preset || pass2Preset != last_pass2_preset || second != last_second_pass) {
        next_check = now + 2000;
        last_preset = preset;
        last_pass2_preset = pass2Preset;
        last_second_pass = second;
        if (g_dllDir.empty()) g_dllDir = Util::DllPath().remove_filename();
        const auto exeDir = Util::ExePath().remove_filename();
        auto presetMissing = [&](uint32_t p) -> bool {
            if (xrfg::neural_hosted::is_hosted_preset(p))
                return !xrfg::neural_hosted::find_assets_root_for_preset(p, g_dllDir, exeDir).has_value();
            return !FindNgxModelDll(g_dllDir, exeDir).has_value();
        };
        missing = presetMissing(preset) || (second && presetMissing(pass2Preset));
    }
    return missing;
}

const char* FailureReason() {
    if (g_runtime.failed) return g_runtime.reason;
    if (NrConfiguration::Instance()->DlssNrSecondPass.value_or_default())
        for (const auto& [handle, nr] : g_nrByHandle)
            if (nr.secondFailed) return nr.secondReason.c_str();
    return "";
}

// V23072 deliberately records no timestamp queries for Neural Rendering. The
// old three-slot query ring had no retirement fence and became invalid once
// OFXR kept more than three game command lists in flight.
std::optional<double> LastGpuTime() { return std::nullopt; }

void RequestCapture(unsigned int frames)
{
    if (!NrFlightTrace::Enabled()) return;
    g_capture.request(frames);
}

bool CaptureInProgress() { return g_capture.isActive(); }

void ReleaseForHandleLocked(unsigned int sourceHandleId)
{
    NrRetirementScope retirementScope(sourceHandleId);
    const auto it = g_nrByHandle.find(sourceHandleId);

    if (it == g_nrByHandle.end())
        return;

    NrPerHandle& nr = it->second;
    ResetPostTonemapQueue(nr);
    ParkSecondPass(nr);
    ParkNrFeature(nr.feature);
    ParkNrHost(nr.host);
    ParkNrParams(nr.params);
    ParkNrEvaluateParams(nr);
    ParkNrCodec(nr.compose);

    for (ID3D12Resource** r : { &nr.output, &nr.colorCopy, &nr.colorRegion, &nr.hdrCopy, &nr.colorSmall, &nr.exposure, &nr.depthSmall, &nr.motionSmall, &nr.resolveCopy, &nr.foveaFeatherCopy,
                                &nr.prevColor, &nr.flowCoarse, &nr.depthClone, &nr.motionClone })
        ParkNrResource(*r);

    g_nrByHandle.erase(it);
    LOG_INFO("DLSS-NR retired state for source handle {}", sourceHandleId);
}

void ReleaseForHandle(unsigned int sourceHandleId)
{
    std::lock_guard<std::mutex> nrLock(g_nrMutex);ReleaseForHandleLocked(sourceHandleId);
}

void AbandonCommandListSubmission(const std::vector<NrSubmissionReceipt>& receipts)
{
    std::lock_guard<std::mutex> nrLock(g_nrMutex);
    std::vector<unsigned int> abandoned;
    {
        std::lock_guard<std::mutex> flightLock(g_nrFlightMutex);
        for(const auto& receipt:receipts) {
            const auto token=std::static_pointer_cast<NrRetirementToken>(receipt.lifetime);
            if(!token||!token->awaitingSubmission||token->recording!=receipt.recording||
                token->handle!=receipt.handle||token->list!=receipt.list)continue;
            token->awaitingSubmission=false;token->abandoned=true;
            (void)g_nrSubmissionLedger.Complete(receipt);
            const auto flight=g_nrFlights.find(receipt.handle);
            if(flight!=g_nrFlights.end()&&flight->second.recording==receipt.recording)
                abandoned.push_back(receipt.handle);
        }
    }
    // The initialization/evaluation commands never reached a GPU queue. Drop
    // this history so a later native SR evaluation creates fresh vendor state.
    for(auto handle:abandoned) {
        ReleaseForHandleLocked(handle);
        std::lock_guard<std::mutex> flightLock(g_nrFlightMutex);g_nrFlights.erase(handle);
    }
}

void ObserveCommandList(ID3D12GraphicsCommandList* list) noexcept
{
    if (!list) return;
    auto& tracker = CommandListStateTracker::instance();
    if (!tracker.tracking_enabled()) {
        tracker.note_disabled_observe();
        return;
    }
    try {
        auto native = NrNativeCommandList(list);
        if (!native) return;
        const auto mask = tracker.observe(native.Get());
        static std::atomic_bool logged{false};
        if (mask && !logged.exchange(true, std::memory_order_acq_rel))
            LOG_INFO("DLSS-NR command-list state hooks installed mask=0x{:X}", mask);
    } catch (...) {}
}

void OnCommandListReset(ID3D12GraphicsCommandList* list, ID3D12PipelineState* initialState) noexcept
{
    if (!list) return;
    auto& tracker = CommandListStateTracker::instance();
    if (!tracker.tracking_enabled()) return;
    try {
        auto native = NrNativeCommandList(list);
        if (native) tracker.on_reset(native.Get(), initialState);
    } catch (...) {}
}

void Shutdown()
{
    CommandListStateTracker::instance().clear_all();
    std::lock_guard<std::mutex> nrLock(g_nrMutex);

    // Never free game-recorded commands during session teardown before their
    // real queue submission retires. Process-lifetime ownership is preferable
    // to invalidating a vendor feature still referenced by the GPU.
    std::vector<std::shared_ptr<NrRetirementToken>> pending;
    {
        std::scoped_lock flightLock(g_nrFlightMutex);
        for (const auto& [handle, flight] : g_nrFlights)
        {
            (void) handle;
            pending.push_back(flight.retirement);
            for (const auto& entry : flight.submitted)
            {
                if (entry.retirement)
                    pending.push_back(entry.retirement);
            }
        }
    }
    if (!std::all_of(pending.begin(), pending.end(), TokenRetired) ||
        !std::all_of(g_nrRetired.begin(), g_nrRetired.end(),
            [](const NrRetired& retired) { return TokenRetired(retired.retirement); }))
    {
        LOG_WARN("NR shutdown retained outstanding native submissions");
        return;
    }

    // All native submissions above are proven retired. Include the optional
    // histories in the same release path, rather than freeing raw members
    // through unique_ptr while their vendor objects remain alive.
    for (auto& [handleId, nr] : g_nrByHandle) {
        NrRetirementScope retirementScope(handleId);
        ParkSecondPass(nr);
    }
    for (auto& r : g_nrRetired)
    {
        if (r.feature != nullptr && g_runtime.release != nullptr)
            g_runtime.release(r.feature);

        if (r.resource != nullptr)
            r.resource->Release();

        if (r.params != nullptr && NrNgxCore::D3D12_DestroyParameters() != nullptr)
            NrNgxCore::D3D12_DestroyParameters()(r.params);
    }

    g_nrRetired.clear();

    for (auto& [handleId, nr] : g_nrByHandle)
    {
        ResetPostTonemapQueue(nr);
        if (nr.feature != nullptr && g_runtime.release != nullptr)
            g_runtime.release(nr.feature);

        if (nr.params != nullptr && NrNgxCore::D3D12_DestroyParameters() != nullptr)
            NrNgxCore::D3D12_DestroyParameters()(nr.params);

        if (NrNgxCore::D3D12_DestroyParameters() != nullptr)
        {
            for (auto& slot : nr.evaluateParams)
            {
                if (slot.params != nullptr)
                    NrNgxCore::D3D12_DestroyParameters()(slot.params);
            }
        }

        for (ID3D12Resource* r : { nr.output, nr.colorCopy, nr.colorRegion, nr.hdrCopy, nr.colorSmall, nr.exposure, nr.depthSmall, nr.motionSmall, nr.resolveCopy,
                                   nr.foveaFeatherCopy, nr.prevColor, nr.flowCoarse, nr.depthClone, nr.motionClone })
        {
            if (r != nullptr)
                r->Release();
        }
    }

    g_nrByHandle.clear();
    g_nrNextAutoEye = 0;
    for (ID3D12Device* dev : g_hostedDevices) {
        if (dev) NrHost::ReleaseDevice(dev);
    }
    g_hostedDevices.clear();

    {
        std::lock_guard<std::mutex> flightLock(g_nrFlightMutex);
        g_nrSubmissionLedger.Clear();
        g_nrFlights.clear();
        g_nrQueueFences.clear();
    }
    g_nrRetirementSkips.store(0, std::memory_order_release);
    g_nrRetirementSignalFailed.store(false, std::memory_order_release);

    g_capture.release();
    g_captureRetirements.clear();
}
} // namespace DlssNr

namespace xrfg::neural_rendering {
void configure(const Settings& settings) {
    std::scoped_lock lock(DlssNr::g_nrMutex);
    auto& c=*NrConfiguration::Instance();
    const bool presetChanged =
        c.DlssNrPreset.value_or_default() != settings.preset ||
        c.DlssNrPass2Preset.value_or_default() != settings.pass2_preset ||
        c.DlssNrSecondPass.value_or_default() != settings.second_pass ||
        c.DlssNrSecondPassCustom.value_or_default() != settings.second_pass_custom;
    if (settings.enabled && g_runtime.failed && (!c.DlssNrEnabled.value_or_default() || presetChanged)) {
        // Explicit OFF->ON or model switch clears latched failures cleanly.
        while(!g_nrByHandle.empty())DlssNr::ReleaseForHandleLocked(g_nrByHandle.begin()->first);
        DlssNr::RetryAfterFailure();g_nrLastSubmittedMs.store(0,std::memory_order_release);
    }
    c.DlssNrEnabled=settings.enabled;
    const uint32_t effectiveInject = (settings.inject_point == 0u && !settings.before_sr)
        ? 1u : std::min(settings.inject_point, 2u);
    c.DlssNrInjectPoint=effectiveInject;
    c.DlssNrRunBeforeSr=(effectiveInject == 0u);
    g_nrEnabledFlag.store(settings.enabled, std::memory_order_release);
    g_postTonemapActive.store(settings.enabled && effectiveInject == 2u, std::memory_order_release);
    if (!settings.enabled || effectiveInject == 2u) {
        g_postTonemapFallbackActive.store(false, std::memory_order_release);
        g_nrFallbackWaitStartMs.store(0, std::memory_order_release);
    }
    c.DlssNrSecondPass=settings.second_pass;
    c.DlssNrSecondPassCustom=settings.second_pass_custom;
    c.DlssNrPass2Preset=settings.pass2_preset;
    c.DlssNrPass2Style=settings.pass2_style;
    c.DlssNrPass2Intensity=std::clamp(settings.pass2_intensity,0.f,5.f);
    c.DlssNrPass2LocalStructure=settings.pass2_local_structure;
    c.DlssNrPass2LocalTone=settings.pass2_local_tone;
    c.DlssNrGlobalTone=std::clamp(settings.global_tone,0.f,2.f);
    c.DlssNrExposureMode=std::min(settings.exposure_mode,2u);
    if (!settings.enabled) {
        if (!g_nrByHandle.empty()) {
            while (!g_nrByHandle.empty()) DlssNr::ReleaseForHandleLocked(g_nrByHandle.begin()->first);
            g_nrLastSubmittedMs.store(0, std::memory_order_release);
        }
        if (!g_nrRetired.empty()) TickNrRetired(); // polling only; never wait in settings
    } else {
        if (effectiveInject == 2u) {
            DlssNr::RetireInactiveStageHandlesLocked(true);
        } else if (!g_postTonemapFallbackActive.load(std::memory_order_acquire)) {
            DlssNr::RetireInactiveStageHandlesLocked(false);
        }
        if (!settings.second_pass) {
            bool parked = false;
            for (auto& [handle, nr] : g_nrByHandle) {
                if (!nr.second && !nr.secondClamp && !nr.secondFailed) continue;
                NrRetirementScope retirementScope(handle);
                ParkSecondPass(nr);
                parked = true;
            }
            if (parked) TickNrRetired(); // polling only; never wait in settings
        }
    }
    c.DlssNrPreset=settings.preset;
    c.DlssNrIntensity=std::clamp(settings.intensity,0.f,5.f);
    c.DlssNrStyle=settings.style;
    c.DlssNrLocalStructure=settings.local_structure;
    c.DlssNrLocalTone=settings.local_tone;
    c.DlssNrSkinStructure=settings.skin_structure;
    c.DlssNrAutoMask=settings.auto_mask;
    c.DlssNrTransferStrength=settings.transfer_strength;
    c.DlssNrColourStrength=settings.colour_strength;
    c.DlssNrMaxRatio=std::max(1.f,settings.max_ratio);
    c.DlssNrDebugView=settings.debug_view;
    c.DlssNrCompare=settings.compare;
    c.DlssNrCompareSplit=std::clamp(settings.compare_split,0.f,1.f);
    c.DlssNrCompareZoom=std::max(1.f,settings.compare_zoom);
    c.DlssNrCompareSwap=settings.compare_swap;
    c.DlssNrWorkingScale=std::clamp(settings.working_scale,.25f,1.f);
    c.DlssNrWhitePointScale=std::max(.001f,settings.white_point_scale);
    c.DlssNrFoveated=settings.foveated_enabled;
    c.DlssNrFoveatedWidth=std::clamp(settings.foveated_width,.20f,.90f);
    c.DlssNrFoveatedHeight=std::clamp(settings.foveated_height,.20f,.90f);
    c.DlssNrFoveatedOffsetX=std::clamp(settings.foveated_offset_x,-.25f,.25f);
    c.DlssNrFoveatedOffsetY=std::clamp(settings.foveated_offset_y,-.25f,.25f);
    c.DlssNrFoveatedTransition=std::clamp(settings.foveated_transition,.02f,.25f);
    c.DlssNrFoveatedElliptical=settings.foveated_elliptical;
    c.DlssNrFoveatedDebugBox=settings.foveated_debug_box;
    c.DlssNrFoveatedSwapEyes=settings.foveated_swap_eyes;
    c.LogToFile=settings.diagnostic_logging;
    NrFlightTrace::SetEnabled(settings.diagnostic_logging);
    NrFlightTrace::SetCrashEnabled(settings.crash_debug);
    if(settings.crash_debug)static_cast<void>(NrFlightTrace::GetState()); // preallocate before a fault
    DeviceRemovalDred::EnableDiagnosticsOnce();
    if (settings.enabled) DlssNr::CommandListStateTracker::instance().set_tracking_enabled(true);
}
void before_sr(unsigned int handle,ID3D12GraphicsCommandList* list,
    const NVSDK_NGX_Parameter* parameters,ID3D12CommandQueue* queue,int explicit_eye) {
    g_lastDlssSrCallMs.store(GetTickCount64(), std::memory_order_release);
    g_postTonemapFallbackActive.store(false, std::memory_order_release);
    DlssNr::EvaluateBeforeUpscale(handle,list,parameters,queue,explicit_eye);
}
std::shared_ptr<void> observe_device_removal(IUnknown* owner) noexcept {
    if(!NrFlightTrace::crashEnabled.load(std::memory_order_relaxed))return {};
    try{return DeviceRemovalDred::Monitor::Observe(owner,Util::DllPath().parent_path());}
    catch(...){return {};}
}
void after_sr(unsigned int handle,ID3D12GraphicsCommandList* list,
    const NVSDK_NGX_Parameter* parameters,ID3D12CommandQueue* queue,int explicit_eye) {
    g_lastDlssSrCallMs.store(GetTickCount64(), std::memory_order_release);
    g_postTonemapFallbackActive.store(false, std::memory_order_release);
    DlssNr::EvaluateAfterUpscale(handle,list,parameters,queue,explicit_eye);
}
bool post_tonemap_active() noexcept {
    if (g_postTonemapActive.load(std::memory_order_acquire))
        return true;
    if (!g_nrEnabledFlag.load(std::memory_order_acquire))
        return false;
    const uint64_t now = GetTickCount64();
    const uint64_t lastSr = g_lastDlssSrCallMs.load(std::memory_order_acquire);
    if (lastSr != 0 && now >= lastSr && (now - lastSr) < 3000) {
        g_postTonemapFallbackActive.store(false, std::memory_order_release);
        g_nrFallbackWaitStartMs.store(0, std::memory_order_release);
        return false;
    }
    uint64_t expected = 0;
    g_nrFallbackWaitStartMs.compare_exchange_strong(expected, now, std::memory_order_acq_rel);
    const uint64_t start = expected ? expected : now;
    if (now >= start && (now - start) >= 2500) {
        g_postTonemapFallbackActive.store(true, std::memory_order_release);
        return true;
    }
    return false;
}
bool post_tonemap(const PostTonemapRequest& request) {
    return DlssNr::EvaluatePostTonemap(request);
}
std::vector<SubmissionReceipt> take_submission_receipts(unsigned int count,
    ID3D12CommandList* const* lists) {
    auto native=DlssNr::TakeCommandListSubmissionReceipts(count,lists);
    std::vector<SubmissionReceipt> result;result.reserve(native.size());
    for(const auto& r:native)result.push_back({r.handle,r.recording,r.list,r.lifetime});return result;
}
void complete_submission(ID3D12CommandQueue* queue,const std::vector<SubmissionReceipt>& receipts) {
    std::vector<DlssNr::NrSubmissionReceipt> native;native.reserve(receipts.size());
    for(const auto& r:receipts)native.push_back({r.handle,r.recording,r.list,r.lifetime});
    DlssNr::CompleteCommandListSubmission(queue,native);
}
void abandon_submission(const std::vector<SubmissionReceipt>& receipts) {
    std::vector<DlssNr::NrSubmissionReceipt> native;native.reserve(receipts.size());
    for(const auto& r:receipts)native.push_back({r.handle,r.recording,r.list,r.lifetime});
    DlssNr::AbandonCommandListSubmission(native);
}
void retire_handle(unsigned int handle){DlssNr::ReleaseForHandle(handle);}
void retry(){std::scoped_lock lock(DlssNr::g_nrMutex);DlssNr::RetryAfterFailure();}
Status status() {
    std::scoped_lock lock(DlssNr::g_nrMutex);
    if (!g_nrRetired.empty()) TickNrRetired();
    const auto& c=*NrConfiguration::Instance();
    return {c.DlssNrEnabled.value_or_default(),c.DlssNrEnabled.value_or_default() && DlssNr::IsRunning(),
        c.DlssNrRunBeforeSr.value_or_default(),DlssNr::FailureReason(),g_successfulEvaluations,
        c.DlssNrEnabled.value_or_default() && DlssNr::ModelMissing(),
        c.DlssNrEnabled.value_or_default() && DlssNr::IsRunning() &&
            g_postTonemapFallbackActive.load(std::memory_order_acquire)};
}
void set_command_list_tracking_enabled(bool enabled) noexcept {
    DlssNr::CommandListStateTracker::instance().set_tracking_enabled(enabled);
}
void observe_command_list(ID3D12GraphicsCommandList* list) noexcept {
    DlssNr::ObserveCommandList(list);
}
void on_command_list_reset(ID3D12GraphicsCommandList* list, ID3D12PipelineState* initial_state) noexcept {
    DlssNr::OnCommandListReset(list, initial_state);
}
bool run_with_preserved_command_list_state(
    ID3D12GraphicsCommandList* list,
    bool (*fn)(void*) noexcept,
    void* context) noexcept {
    if (!fn) return false;
    if (!list) return fn(context);
    try {
        auto native = DlssNr::NrNativeCommandList(list);
        if (native && !DlssNr::CommandListStateTracker::instance().ensure_ready(native.Get()))
            return false;
        DlssNr::CommandListStateTracker::Scope guard(list, native.Get(), nullptr);
        return fn(context);
    } catch (...) {
        return false;
    }
}
void shutdown(){DlssNr::Shutdown();}
void request_capture(unsigned int frames) {
    std::scoped_lock lock(DlssNr::g_nrMutex);DlssNr::RequestCapture(frames);
}
}
