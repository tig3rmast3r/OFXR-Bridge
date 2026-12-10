#include "xrfg/two_frame_capture.hpp"
#include "xrfg/two_frame_capture_budget.hpp"
#include "xrfg/diagnostic_hotkeys.hpp"
#include "xrfg/diagnostic_ring_sink.hpp"
#include "xrfg/bridge_flight_logger.hpp"
#include <sstream>
#include "xrfg/luke_host_config.hpp"


#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace xrfg {
struct TwoFrameAerMotionCapture {
    std::mutex mutex;
    TwoFrameAerMotionInfo info;
    unsigned frame{};
    HRESULT status{E_PENDING};
    std::array<unsigned,7> result{}; // intervals and pixel votes, then patch attempt and support
    std::vector<TwoFrameAerMotionProbe> probes;
};
namespace {

using Microsoft::WRL::ComPtr;
constexpr std::uint64_t kMaximumBytes = 1280ULL * 1024ULL * 1024ULL;
constexpr std::size_t kMaximumImages = 48;
constexpr std::size_t kMaximumNrImages = 48;
constexpr std::uint64_t kMaximumNrBytes = 768ULL * 1024ULL * 1024ULL;
constexpr std::uint64_t kMaximumDeliveryBytes=1024ULL*1024ULL*1024ULL;
constexpr std::size_t kMaximumDeliveryImages=32,kMaximumDeliveries=8;
constexpr std::size_t kMaximumMarkerImages=16;
constexpr std::uint64_t kMaximumMarkerBytes=2ULL*1024*1024;
constexpr std::array kCaptureImageLimits{kMaximumImages,kMaximumNrImages,kMaximumDeliveryImages,kMaximumMarkerImages};
constexpr std::array kCaptureByteLimits{kMaximumBytes,kMaximumNrBytes,kMaximumDeliveryBytes,kMaximumMarkerBytes};
int capture_pool(std::string_view stage) {
    if(stage.starts_with("nr_"))return 1;
    if(stage.starts_with("fg_delivery_"))return 2;
    return stage==kVulkanMarkerCaptureStage?3:0;
}

struct Shot {
    TwoFrameImageInfo info{};
    std::uint32_t frame{};
    D3D12_RESOURCE_DESC description{};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    std::uint64_t row_bytes{};
    std::uint64_t bytes{};
    ComPtr<ID3D12Resource> readback;
    std::vector<std::byte> cpu_pixels;
    bool cpu_ready{}; // Session::mutex; publish only after the owner-thread Map/copy.
    ComPtr<ID3D12CommandList> producer_list;
    ComPtr<ID3D12CommandAllocator> owned_allocator;
    ComPtr<ID3D12Fence> fence;
    std::uint64_t fence_value{};
    HRESULT status{S_OK};
};

struct ContractShot {
    TwoFrameGuideContract info{};
    std::uint32_t frame{};
};

struct TimelineShot {
    std::uint32_t frame{};
    const char* stream{};
    std::int64_t code{};
    std::uint64_t serial{};
    std::uint64_t display_time{};
    std::uint64_t detail{};
};

struct Session {
    std::mutex mutex;
    std::condition_variable delivery_changed;
    std::vector<TwoFrameDelivery> deliveries;
    std::vector<TwoFrameDeliveryView> delivery_views;
    bool want_deliveries{},accept_deliveries{true};
    bool uevr_history_claimed{};
    ComPtr<ID3D12Device> footprint_device; // CPU staging layout only; never a native binding
    std::vector<std::shared_ptr<Shot>> shots;
    std::vector<ContractShot> contracts;
    std::vector<TwoFrameNativeDlssgEvaluation> native_dlssg_evaluations;
    std::vector<TwoFrameNrEvaluation> nr_evaluations;
    std::vector<std::uint64_t> nr_handles;
    std::vector<TimelineShot> timeline;
    std::vector<std::shared_ptr<TwoFrameAerMotionCapture>> aer_motion;
    std::vector<std::uint64_t> dlssg_streams;
    std::vector<std::uint64_t> application_swapchains;
    std::filesystem::path directory;
    std::string settings;
    std::array<std::uint64_t,4> allocated{};
    std::uint32_t dropped_images{};
    std::uint32_t suppressed_upstream_images{};
    TwoFrameCaptureStageBudget stage_budget;
    bool sealed{};
    bool automatic_origin_loss{};
    std::atomic_bool write_finished{false};
    std::atomic_bool safe_to_release{true};
};

struct Manager {
    std::mutex mutex;
    std::shared_ptr<Session> session;
    std::atomic_bool has_session{};
    std::atomic_bool delivery_active{};
    std::atomic_uint32_t active_frame{};
    bool pending_start{};
    DiagnosticKeyEdge capture_key;
    bool afw_completed_frame{};
    std::uint32_t observed_end_frames{};
    std::thread writer;

    ~Manager() {
        if (writer.joinable()) writer.join();
    }
};

Manager& manager() {
    static Manager value;
    return value;
}

std::string capture_settings() {
    HMODULE module{}; wchar_t runtime[32768]{};
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
        GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&manager), &module);
    GetModuleFileNameW(module, runtime, 32768);
    const auto root=std::filesystem::path(runtime).parent_path();
    const auto game=luke_host_game_directory();
    const auto provider=luke_host_provider(game,root/L"PDAFWPlugin.dll");
    std::string result="AFW provider selected: "+provider.string()+"\n";
    wchar_t nr_path[32768]{};if(auto model=GetModuleHandleW(L"nvngx_dlssnr.dll")) {
        const auto n=GetModuleFileNameW(model,nr_path,32768);
        if(n && n<32768)result+="Loaded NR model: "+std::filesystem::path(nr_path).string()+"\n";
    }
    result+="OFXR runtime: "+root.string()+"\n";
    result+="Actual per-evaluation AFW debug/mode: guide-contracts.tsv\n";
    result+="Odd serial is left: "+std::to_string(luke_host_odd_serial_is_left(game,root/L"ofxr_bridge.ini"))+"\n";
    for(const auto& path:{root/L"ofxr_bridge.ini",game/L"ofxr_bridge.ini",game/L"RealVR.ini"}) {
        std::ifstream file(path,std::ios::binary);
        if(!file)continue;
        std::string contents(65536,'\0');file.read(contents.data(),contents.size());
        contents.resize(static_cast<std::size_t>(file.gcount()));
        result+="\n--- "+path.string()+" ---\n"+contents;
    }
    return result;
}

DXGI_FORMAT typed_format(DXGI_FORMAT format) noexcept {
    switch (format) {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS:
        return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R16G16_TYPELESS:
        return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32_TYPELESS:
        return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:
        return DXGI_FORMAT_R16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
    default:
        return format;
    }
}

D3D12_RESOURCE_BARRIER barrier(
    ID3D12Resource* resource, UINT subresource,
    D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) noexcept {
    D3D12_RESOURCE_BARRIER value{};
    value.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    value.Transition.pResource = resource;
    value.Transition.Subresource = subresource;
    value.Transition.StateBefore = before;
    value.Transition.StateAfter = after;
    return value;
}

ComPtr<IUnknown> identity(IUnknown* object) noexcept {
    ComPtr<IUnknown> result;
    if (object) object->QueryInterface(IID_PPV_ARGS(result.GetAddressOf()));
    return result;
}

std::filesystem::path writable_capture_directory(const std::filesystem::path& preferred,
    const std::filesystem::path& fallback,const std::filesystem::path& name) {
    std::error_code ec;auto result=preferred/name;std::filesystem::create_directories(result,ec);
    if(!ec)return result;
    result=fallback/name;std::filesystem::create_directories(result,ec);return result;
}
std::filesystem::path capture_directory() {
    std::array<wchar_t, 32768> path{};
    const DWORD length = GetModuleFileNameW(nullptr, path.data(),
        static_cast<DWORD>(path.size()));
    const auto root = length && length < path.size()
        ? std::filesystem::path(path.data()).parent_path()
        : std::filesystem::temp_directory_path();
    SYSTEMTIME time{};
    GetLocalTime(&time);
    static std::atomic_uint32_t sequence{0};
    wchar_t name[128]{};
    swprintf_s(name, L"ofxr-capture-v23286-%lu-%04u%02u%02u-%02u%02u%02u-%03u-%u",
        GetCurrentProcessId(), time.wYear, time.wMonth, time.wDay,
        time.wHour, time.wMinute, time.wSecond, time.wMilliseconds,
        ++sequence);
    wchar_t appdata[32768]{};const auto n=GetEnvironmentVariableW(L"LOCALAPPDATA",appdata,32768);
    const auto fallback=n && n<32768 ? std::filesystem::path(appdata)/L"ofxr-bridge"/L"Captures" : std::filesystem::temp_directory_path();
    return writable_capture_directory(root,fallback,name);
}

std::shared_ptr<Shot> prepare_shot(
    const std::shared_ptr<Session>& session, std::uint32_t frame,
    const TwoFrameImageInfo& info, ID3D12Device* device,
    ID3D12Resource* source, const D3D12_RESOURCE_DESC* cpu_description=nullptr) {
    if (!session || !device || (!source&&!cpu_description) || !info.stage) return {};
    {
        std::scoped_lock lock(session->mutex);
        if (session->sealed) return {};
        if(device && !session->footprint_device)session->footprint_device=device;
        if (!session->stage_budget.accept(info.stage)) {
            ++session->suppressed_upstream_images;
            return {};
        }
    }
    auto shot = std::make_shared<Shot>();
    shot->info = info;
    shot->frame = frame;
    shot->description = cpu_description?*cpu_description:source->GetDesc();
    const auto& desc = shot->description;
    const auto format = typed_format(desc.Format);
    const bool supported_format =
        format == DXGI_FORMAT_R32G32B32A32_FLOAT ||
        format == DXGI_FORMAT_R16G16B16A16_FLOAT ||
        format == DXGI_FORMAT_R32G32_FLOAT ||
        format == DXGI_FORMAT_R11G11B10_FLOAT ||
        format == DXGI_FORMAT_R10G10B10A2_UNORM ||
        format == DXGI_FORMAT_R8G8B8A8_UNORM ||
        format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
        format == DXGI_FORMAT_R16G16_FLOAT ||
        format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
        format == DXGI_FORMAT_R24G8_TYPELESS ||
        format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
        format == DXGI_FORMAT_R32G8X24_TYPELESS ||
        format == DXGI_FORMAT_D32_FLOAT ||
        format == DXGI_FORMAT_R32_FLOAT ||
        format == DXGI_FORMAT_R8G8_UNORM ||
        format == DXGI_FORMAT_R16_FLOAT ||
        format == DXGI_FORMAT_R16_UNORM ||
        format == DXGI_FORMAT_B8G8R8A8_UNORM ||
        format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D ||
        desc.SampleDesc.Count != 1 || desc.MipLevels == 0 ||
        info.slice >= desc.DepthOrArraySize || !supported_format) {
        shot->status = E_INVALIDARG;
    } else {
        D3D12_RESOURCE_DESC typed = desc;
        typed.Format = format;
        const UINT subresource = info.slice * desc.MipLevels;
        device->GetCopyableFootprints(&typed, subresource, 1, 0,
            &shot->footprint, nullptr, &shot->row_bytes, &shot->bytes);
        if (shot->bytes == 0 || shot->bytes > 128ULL * 1024ULL * 1024ULL) {
            shot->status = E_OUTOFMEMORY;
        } else {
            std::scoped_lock lock(session->mutex);
            const auto pool=capture_pool(info.stage);
            auto& allocated=session->allocated[pool];
            const auto limit=kCaptureByteLimits[pool];
            if (allocated + shot->bytes > limit) {
                shot->status = E_OUTOFMEMORY;
            } else {
                allocated += shot->bytes;
            }
        }
        if (SUCCEEDED(shot->status) && cpu_description) {
            shot->cpu_pixels.resize(static_cast<std::size_t>(shot->bytes));
        } else if (SUCCEEDED(shot->status)) {
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC buffer{};
            buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            buffer.Width = shot->bytes;
            buffer.Height = 1;
            buffer.DepthOrArraySize = 1;
            buffer.MipLevels = 1;
            buffer.SampleDesc.Count = 1;
            buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            shot->status = device->CreateCommittedResource(&heap,
                D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
                nullptr, IID_PPV_ARGS(shot->readback.GetAddressOf()));
        }
    }
    {
        std::scoped_lock lock(session->mutex);
        const auto pool=capture_pool(info.stage);
        if (!session->sealed && std::count_if(session->shots.begin(),session->shots.end(),[&](const auto& existing){
                return capture_pool(existing->info.stage)==pool;
            }) < kCaptureImageLimits[pool])
            session->shots.push_back(shot);
        else {
            ++session->dropped_images;
            return {};
        }
    }
    return shot;
}

void record_copy(
    Shot& shot, ID3D12GraphicsCommandList* list,
    ID3D12Resource* source, D3D12_RESOURCE_STATES source_state) noexcept {
    if (FAILED(shot.status) || !list || !source) return;
    const UINT subresource = shot.info.slice * shot.description.MipLevels;
    const UINT barrier_subresource =
        (shot.description.Format == DXGI_FORMAT_D32_FLOAT_S8X24_UINT ||
         shot.description.Format == DXGI_FORMAT_R32G8X24_TYPELESS ||
         shot.description.Format == DXGI_FORMAT_D24_UNORM_S8_UINT ||
         shot.description.Format == DXGI_FORMAT_R24G8_TYPELESS)
            ? D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES : subresource;
    if (source_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        const auto before = barrier(source, barrier_subresource, source_state,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->ResourceBarrier(1, &before);
    }
    D3D12_TEXTURE_COPY_LOCATION target{};
    target.pResource = shot.readback.Get();
    target.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    target.PlacedFootprint = shot.footprint;
    D3D12_TEXTURE_COPY_LOCATION origin{};
    origin.pResource = source;
    origin.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    origin.SubresourceIndex = subresource;
    list->CopyTextureRegion(&target, 0, 0, 0, &origin, nullptr);
    if (source_state != D3D12_RESOURCE_STATE_COPY_SOURCE) {
        const auto after = barrier(source, barrier_subresource,
            D3D12_RESOURCE_STATE_COPY_SOURCE, source_state);
        list->ResourceBarrier(1, &after);
    }
}

bool completed(const Shot& shot) noexcept {
    if (!shot.cpu_pixels.empty()) return shot.cpu_ready;
    return shot.fence && shot.fence_value &&
        shot.fence->GetCompletedValue() >= shot.fence_value;
}

void write_aer_motion(const std::shared_ptr<Session>& session) {
    // The session is sealed, so only completion of existing receipts can race.
    if(session->aer_motion.empty())return;
    std::ofstream decisions(session->directory/L"aer-motion-decisions.tsv",std::ios::binary);
    std::ofstream samples(session->directory/L"aer-motion-probes.tsv",std::ios::binary);
    decisions<<"frame\teye\tpublication\ttoken\tstream\tnative_sequence\tswapchain\trelease_serial\tadjacent_token\tsame_eye_token\tretained_adjacent_token\tretained_same_eye_token\tstatus\theld\thistory_enabled\tinterval\tmiddle_interval\tvotes_n1\tvotes_n2\tmotion_format\tslice\tmotion_size\tmotion_scale\tjitter\tcurrent_rect\tadjacent_rect\tsame_eye_rect\tprobe_count\tpatch_attempted\tpatch_support_n1\tpatch_support_n2\n";
    samples<<"frame\teye\tpublication\tprobe\ttexel_x\ttexel_y\tcurrent_u\tcurrent_v\tnative_u\tnative_v\traw_x\traw_y\ttarget_native_u\ttarget_native_v\tadjacent_u\tadjacent_v\tsame_eye_u\tsame_eye_v\terror_n1\terror_n2\tflags\n";
    decisions<<std::setprecision(9);
    samples<<std::setprecision(9);
    for(const auto& entry:session->aer_motion) {
        std::scoped_lock lock(entry->mutex);
        const auto& i=entry->info;
        decisions<<entry->frame<<'\t'<<i.eye<<'\t'<<i.publication<<'\t'<<i.token<<'\t'<<i.stream<<'\t'<<i.native_sequence
            <<'\t'<<i.swapchain<<'\t'<<i.release_serial<<'\t'<<i.adjacent_token<<'\t'<<i.same_eye_token
            <<'\t'<<i.retained_adjacent_token<<'\t'<<i.retained_same_eye_token<<'\t'
            <<std::hex<<static_cast<std::uint32_t>(entry->status)<<std::dec<<'\t'<<i.held<<'\t'<<i.history_enabled;
        for(auto result:std::span(entry->result).first<4>())decisions<<'\t'<<result;
        decisions<<'\t'<<i.motion_format<<'\t'<<i.slice;
        const auto array=[&](const auto& values) {
            decisions<<'\t';
            for(unsigned n=0;n<values.size();++n){if(n)decisions<<',';decisions<<values[n];}
        };
        array(i.motion_size);array(i.scale);array(i.jitter);
        array(i.current_rect);array(i.adjacent_rect);array(i.same_eye_rect);
        decisions<<'\t'<<entry->probes.size();
        for(auto result:std::span(entry->result).subspan<4>())decisions<<'\t'<<result;
        decisions<<'\n';
        for(unsigned n=0;n<entry->probes.size();++n) {
            const auto& p=entry->probes[n];
            samples<<entry->frame<<'\t'<<i.eye<<'\t'<<i.publication<<'\t'<<n<<'\t'<<p.texel[0]<<'\t'<<p.texel[1];
            for(const auto& xy:{p.current_uv,p.native_uv,p.raw_motion,p.target_native_uv,p.adjacent_uv,p.same_eye_uv,p.errors})
                samples<<'\t'<<xy[0]<<'\t'<<xy[1];
            samples<<'\t'<<p.flags<<'\n';
        }
    }
}

void write_session(const std::shared_ptr<Session>& session) {
    std::error_code ec;
    std::filesystem::create_directories(session->directory, ec);
    std::ofstream manifest(session->directory / L"manifest.tsv", std::ios::binary);
    manifest << "index\tframe\tstage\tstatus\tstream\tdisplay_time\tswapchain\tserial\teye\tslice\tx\ty\twidth\theight\tresource_width\tresource_height\tformat\tsource_format\trow_pitch\trow_bytes\tbytes\tscale_x\tscale_y\tjitter_x\tjitter_y\tfile\tresource_flags\tarray_size\tmip_levels\tsample_count\n";
    std::vector<std::shared_ptr<Shot>> shots;
    std::vector<ContractShot> contracts;
    std::vector<TwoFrameNativeDlssgEvaluation> native_dlssg_evaluations;
    std::vector<TwoFrameNrEvaluation> nr_evaluations;
    std::vector<TimelineShot> timeline;
    std::vector<TwoFrameDelivery> deliveries;
    std::vector<TwoFrameDeliveryView> delivery_views;
    {
        std::scoped_lock lock(session->mutex);
        shots = session->shots;
        nr_evaluations = session->nr_evaluations;
        contracts = session->contracts;
        native_dlssg_evaluations = session->native_dlssg_evaluations;
        timeline = session->timeline;
        deliveries=session->deliveries;delivery_views=session->delivery_views;
    }
    std::ofstream delivery_manifest(session->directory/L"fg-deliveries.tsv",std::ios::binary);
    delivery_manifest<<"token\tpacket\tkind\tsource_cycle\tsource_owner\tsource_serial\tgenerated_index\tcontent_time\tsubmitted_time\tentered_ns\treturned_ns\tresult\tlayer_count\tcompleted\tconfirmed\tcopy_result\n";
    for(const auto& d:deliveries)delivery_manifest<<d.token<<'\t'<<d.packet<<'\t'<<d.kind<<'\t'<<d.source_cycle<<'\t'<<d.source_owner<<'\t'<<d.source_serial<<'\t'<<d.generated_index<<'\t'<<d.content_time<<'\t'<<d.submitted_time<<'\t'<<d.entered_ns<<'\t'<<d.returned_ns<<'\t'<<d.result<<'\t'<<d.layer_count<<'\t'<<d.completed<<'\t'<<d.confirmed<<'\t'<<d.copy_result<<'\n';
    std::ofstream delivery_views_manifest(session->directory/L"fg-delivery-views.tsv",std::ios::binary);
    delivery_views_manifest<<"token\tlayer\tview\tvirtual_chain\tnative_chain\tgeneration\tsource_index\tnative_index\tslice\treference_token\tpose_xyz_xyzw\tfov_lr_ud\trect_xywh\timage_api\timage_result\n";
    delivery_views_manifest<<std::setprecision(9);
    for(const auto& v:delivery_views){
        delivery_views_manifest<<v.token<<'\t'<<v.layer<<'\t'<<v.view<<'\t'<<v.virtual_chain<<'\t'<<v.native_chain<<'\t'<<v.generation<<'\t'<<v.source_index<<'\t'<<v.native_index<<'\t'<<v.slice<<'\t'<<v.reference_token;
        auto array=[&](const auto& a){delivery_views_manifest<<'\t';for(std::size_t i=0;i<a.size();++i){if(i)delivery_views_manifest<<',';delivery_views_manifest<<a[i];}};
        array(v.pose);array(v.fov);array(v.rect);delivery_views_manifest<<'\t'<<v.image_api<<'\t'<<v.image_result<<'\n';
    }
    std::ofstream native_manifest(session->directory / L"native-dlssg-evaluations.tsv", std::ios::binary);
    native_manifest << "frame\tstream\tpublication\tserial\tprevious_serial\treset\tdirect\tresult\tcount\tindex\tflags"
        "\tcolor\tmotion\tdepth\tgenerated\tdisable\twidth\theight\tcolor_format\tinput_color_format"
        "\tbackbuffer_rect\tmotion_rect\tdepth_rect\tmotion_scale\tjitter\tdepth_scale\tnear_far_partition"
        "\tobject_separation\tinvalid_motion\tnear\tfar\tfov\taspect\tposition\tright\tup\tforward"
        "\tview_to_clip\tclip_to_view\tclip_to_lens\tclip_to_previous\tprevious_to_clip\n";
    native_manifest << std::setprecision(9);
    const auto native_array = [&](const auto& values) {
        native_manifest << '\t';
        for (std::size_t i=0;i<values.size();++i) { if(i)native_manifest << ',';native_manifest << values[i]; }
    };
    for (const auto& c : native_dlssg_evaluations) {
        native_manifest << c.frame << '\t' << c.stream << '\t' << c.publication << '\t' << c.serial
            << '\t' << c.previous_serial << '\t' << c.reset << '\t' << c.direct << '\t' << c.result
            << '\t' << c.count << '\t' << c.index << '\t' << c.flags << '\t' << c.color << '\t' << c.motion
            << '\t' << c.depth << '\t' << c.generated << '\t' << c.disable << '\t' << c.width << '\t' << c.height
            << '\t' << c.color_format << '\t' << c.input_color_format;
        native_array(c.backbuffer_rect);native_array(c.motion_rect);native_array(c.depth_rect);
        native_array(c.motion_scale);native_array(c.jitter);
        native_manifest << '\t' << c.depth_scale << '\t' << c.near_far_partition << '\t' << c.object_separation
            << '\t' << c.invalid_motion << '\t' << c.near_plane << '\t' << c.far_plane << '\t' << c.fov << '\t' << c.aspect;
        native_array(c.position);native_array(c.right);native_array(c.up);native_array(c.forward);
        native_array(c.view_to_clip);native_array(c.clip_to_view);native_array(c.clip_to_lens);
        native_array(c.clip_to_previous);native_array(c.previous_to_clip);native_manifest << '\n';
    }
    std::ofstream timeline_manifest(
        session->directory / L"xr-timeline.tsv", std::ios::binary);
    timeline_manifest << "frame\tstream\tcode\tserial\tdisplay_time\tdetail\n";
    for (const TimelineShot& shot : timeline) {
        timeline_manifest << shot.frame << '\t' << shot.stream << '\t'
            << shot.code << '\t' << shot.serial << '\t'
            << shot.display_time << '\t' << shot.detail << '\n';
    }
    std::ofstream guide_manifest(session->directory / L"guide-contracts.tsv",
        std::ios::binary);
    guide_manifest << "frame\tstage\tstream\tpublication\tserial\tprevious_serial"
        "\tsource_eye\tdestination_eye\tmode"
        "\tmotion_vectors_type\tignore_motion_threshold"
        "\tcamera_fov_vertical\tdebug\tclear_before_warping"
        "\tis_hudless_color\tdepth_dilate_mode"
        "\tmotion_width\tmotion_height"
        "\tdepth_width\tdepth_height\toutput_width\toutput_height"
        "\tinput_color_width\tinput_color_height\tinput_depth_width"
        "\tinput_depth_height\tinput_motion_width\tinput_motion_height"
        "\toutput_color_width\toutput_color_height\tdepth_crop_x"
        "\tdepth_crop_y\tmotion_crop_x\tmotion_crop_y"
        "\tscale_x\tscale_y\tjitter_x\tjitter_y\tmotion_scale_x"
        "\tmotion_scale_y\tframe_time_delta_ms\tcamera_near\tcamera_far"
        "\treset\tjittered\tdepth_inverted\tdepth_infinite"
        "\tcamera_position\tcamera_right\tcamera_up\tcamera_forward"
        "\tsource_pose\tdestination_pose"
        "\tsource_orientation\tdestination_orientation"
        "\tview_to_clip\tclip_to_view"
        "\tsource_world_to_view\tsource_view_to_world"
        "\tsource_view_to_clip\tsource_clip_to_view"
        "\tdestination_world_to_view\tdestination_view_to_world"
        "\tdestination_view_to_clip\tdestination_clip_to_view"
        "\tcamera_world_to_view\tcamera_view_to_world"
        "\tcamera_view_to_clip\tcamera_clip_to_view"
        "\traw_camera_motion_included\traw_clip_to_previous_clip\traw_previous_clip_to_clip\tnative_previous_publication\tnative_same_publication\tnative_clip_to_opposite\tnative_clip_to_same\tnative_history_jitter_x\tnative_history_jitter_y"
        "\tmotion_temporal_valid\tmotion_previous_publication\tmotion_middle_publication"
        "\tmotion_current_to_middle_same\tmotion_current_to_previous_same\tmotion_current_to_middle_opposite"
        "\tdepth_native_history_valid\tdepth_native_previous_publication\tdepth_current_to_native_previous"
        "\tcamera_forward_sign\tcamera_up_sign\traw_motion_native_span"
        "\tnative_camera_token\tcolor_origin_token\tnative_production_sequence\tinterleaved_history"
        "\tgta_current_render\tgta_current_mode\tgta_current_yaw\tgta_current_tracking_valid\tgta_current_tracking"
        "\tgta_peer_render\tgta_peer_mode\tgta_peer_yaw\tgta_peer_tracking_valid\tgta_peer_tracking"
        "\tgta_same_render\tgta_same_mode\tgta_same_yaw\tgta_same_tracking_valid\tgta_same_tracking"
        "\tosr_source_dejitter\tosr_history_dejitter\tosr_motion_color_aligned\n";
    const auto write_array = [&guide_manifest](const auto& values) {
        for (std::size_t i = 0; i < values.size(); ++i) {
            if (i) guide_manifest << ',';
            guide_manifest << values[i];
        }
    };
    guide_manifest << std::setprecision(9);
    for (const auto& shot : contracts) {
        const auto& c = shot.info;
        guide_manifest << shot.frame << '\t' << c.stage << '\t'
            << c.stream << '\t' << c.publication << '\t' << c.serial
            << '\t' << c.previous_serial << '\t' << c.source_eye << '\t'
            << c.destination_eye << '\t' << c.mode << '\t'
            << c.motion_vectors_type << '\t'
            << c.ignore_motion_threshold << '\t'
            << c.camera_fov_vertical << '\t' << c.debug << '\t'
            << c.clear_before_warping << '\t' << c.is_hudless_color << '\t'
            << c.depth_dilate_mode << '\t'
            << c.motion_width << '\t' << c.motion_height << '\t'
            << c.depth_width << '\t' << c.depth_height << '\t'
            << c.output_width << '\t' << c.output_height << '\t'
            << c.input_color_width << '\t' << c.input_color_height << '\t'
            << c.input_depth_width << '\t' << c.input_depth_height << '\t'
            << c.input_motion_width << '\t' << c.input_motion_height << '\t'
            << c.output_color_width << '\t' << c.output_color_height << '\t'
            << c.depth_crop_x << '\t' << c.depth_crop_y << '\t'
            << c.motion_crop_x << '\t' << c.motion_crop_y << '\t'
            << c.scale_x << '\t' << c.scale_y << '\t'
            << c.jitter_x << '\t' << c.jitter_y << '\t'
            << c.motion_scale_x << '\t' << c.motion_scale_y << '\t'
            << c.frame_time_delta_ms << '\t' << c.camera_near << '\t'
            << c.camera_far << '\t' << c.reset << '\t' << c.jittered
            << '\t' << c.depth_inverted << '\t' << c.depth_infinite << '\t';
        write_array(c.camera_position); guide_manifest << '\t';
        write_array(c.camera_right); guide_manifest << '\t';
        write_array(c.camera_up); guide_manifest << '\t';
        write_array(c.camera_forward); guide_manifest << '\t';
        write_array(c.source_pose); guide_manifest << '\t';
        write_array(c.destination_pose); guide_manifest << '\t';
        write_array(c.source_orientation); guide_manifest << '\t';
        write_array(c.destination_orientation); guide_manifest << '\t';
        write_array(c.view_to_clip); guide_manifest << '\t';
        write_array(c.clip_to_view); guide_manifest << '\t';
        write_array(c.source_world_to_view); guide_manifest << '\t';
        write_array(c.source_view_to_world); guide_manifest << '\t';
        write_array(c.source_view_to_clip); guide_manifest << '\t';
        write_array(c.source_clip_to_view); guide_manifest << '\t';
        write_array(c.destination_world_to_view); guide_manifest << '\t';
        write_array(c.destination_view_to_world); guide_manifest << '\t';
        write_array(c.destination_view_to_clip); guide_manifest << '\t';
        write_array(c.destination_clip_to_view); guide_manifest << '\t';
        write_array(c.camera_world_to_view); guide_manifest << '\t';
        write_array(c.camera_view_to_world); guide_manifest << '\t';
        write_array(c.camera_view_to_clip); guide_manifest << '\t';
        write_array(c.camera_clip_to_view); guide_manifest << '\t';
        guide_manifest << c.raw_camera_motion_included << '\t';
        write_array(c.raw_clip_to_previous_clip); guide_manifest << '\t';
        write_array(c.raw_previous_clip_to_clip); guide_manifest << '\t';
        guide_manifest << c.native_previous_publication << '\t' << c.native_same_publication << '\t';
        write_array(c.native_clip_to_opposite); guide_manifest << '\t';
        write_array(c.native_clip_to_same); guide_manifest << '\t' << c.native_history_jitter_x << '\t' << c.native_history_jitter_y << '\t';
        guide_manifest << c.motion_temporal_valid << '\t' << c.motion_previous_publication << '\t'
            << c.motion_middle_publication << '\t';
        write_array(c.motion_current_to_middle_same); guide_manifest << '\t';
        write_array(c.motion_current_to_previous_same); guide_manifest << '\t';
        write_array(c.motion_current_to_middle_opposite); guide_manifest << '\t';
        guide_manifest << c.depth_native_history_valid << '\t'
            << c.depth_native_previous_publication << '\t';
        write_array(c.depth_current_to_native_previous); guide_manifest << '\t';
        guide_manifest << c.camera_forward_sign << '\t' << c.camera_up_sign << '\t' << c.raw_motion_native_span
            << '\t' << c.native_camera_token << '\t' << c.color_origin_token
            << '\t' << c.native_production_sequence << '\t' << c.interleaved_history;
        for(unsigned i=0;i<3;++i) {
            guide_manifest << '\t' << c.gta_tracking_render[i] << '\t' << c.gta_tracking_mode[i]
                << '\t' << c.gta_tracking_yaw[i] << '\t' << c.gta_tracking_valid[i] << '\t';
            write_array(c.gta_tracking_poses[i]);
        }
        guide_manifest << '\t';write_array(c.osr_source_dejitter);
        guide_manifest << '\t';write_array(c.osr_history_dejitter);
        guide_manifest << '\t' << c.osr_motion_color_aligned;
        guide_manifest << '\n';
    }
    std::ofstream nr_manifest(session->directory / L"nr-evaluations.tsv", std::ios::binary);
    nr_manifest << "frame\tserial\thandle\tpass\tbefore_sr\thdr\treset\tdepth_inverted\twidth\theight\tguide_width\tguide_height\tflags\tresult\tfeature\tparameters\tcolor\tdepth\tmotion\toutput\tmotion_scale_x\tmotion_scale_y\tworking_scale\twhite_point\ttransfer\tcolour\tpreset\tstyle\tdebug_view\tcompare\tauto_mask\tsecond_pass";
    for(const char* n:{"color","depth","motion","output"})nr_manifest << "\tparameter_" << n << "\tparameter_" << n << "_result";
    for(const char* n:{"intensity","structure","tone","skin"})nr_manifest << "\t" << n << "\tparameter_" << n << "\tparameter_" << n << "_result";
    nr_manifest << '\n' << std::setprecision(9);
    for(const auto& c:nr_evaluations) {
        nr_manifest << c.frame << '\t' << c.serial << '\t' << c.handle << '\t' << c.pass << '\t' << c.before_sr << '\t' << c.hdr << '\t' << c.reset << '\t' << c.depth_inverted
            << '\t' << c.width << '\t' << c.height << '\t' << c.guide_width << '\t' << c.guide_height << '\t' << c.flags << '\t' << c.result << '\t' << c.feature << '\t' << c.parameters;
        for(auto v:c.resources)nr_manifest << '\t' << v;
        nr_manifest << '\t' << c.motion_scale_x << '\t' << c.motion_scale_y << '\t' << c.working_scale << '\t' << c.white_point << '\t' << c.transfer << '\t' << c.colour
            << '\t' << c.preset << '\t' << c.style << '\t' << c.debug_view << '\t' << c.compare << '\t' << c.auto_mask << '\t' << c.second_pass;
        for(unsigned i=0;i<4;++i)nr_manifest << '\t' << c.parameter_resources[i] << '\t' << c.parameter_resource_results[i];
        for(unsigned i=0;i<4;++i)nr_manifest << '\t' << c.tuning[i] << '\t' << c.parameter_tuning[i] << '\t' << c.parameter_tuning_results[i];
        nr_manifest << '\n';
    }
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::seconds(15);
    for (std::size_t index = 0; index < shots.size(); ++index) {
        const auto& shot = *shots[index];
        HRESULT status{};
        {
            std::scoped_lock lock(session->mutex);
            status = shot.status;
        }
        if (SUCCEEDED(status)) {
            bool ready = false;
            while (std::chrono::steady_clock::now() < deadline) {
                {
                    std::scoped_lock lock(session->mutex);
                    status = shot.status;
                    ready = completed(shot);
                }
                if (ready || FAILED(status)) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            if (!ready && SUCCEEDED(status)) {
                status = HRESULT_FROM_WIN32(WAIT_TIMEOUT);
                session->safe_to_release.store(false);
            }
        }
        std::string file;
        if (SUCCEEDED(status)) {
            void* data = nullptr;
            const D3D12_RANGE read_range{0, static_cast<SIZE_T>(shot.bytes)};
            if (!shot.cpu_pixels.empty()) data=const_cast<std::byte*>(shot.cpu_pixels.data());
            else status = shot.readback->Map(0, &read_range, &data);
            if (SUCCEEDED(status) && data) {
                file = "image-" + std::to_string(index) + ".raw";
                std::ofstream raw(session->directory / file, std::ios::binary);
                raw.write(static_cast<const char*>(data),
                    static_cast<std::streamsize>(shot.bytes));
                if (!raw) status = E_FAIL;
                const D3D12_RANGE written{0, 0};
                if (shot.readback) shot.readback->Unmap(0, &written);
            } else if (SUCCEEDED(status)) {
                status = E_FAIL;
            }
        }
        manifest << index << '\t' << shot.frame << '\t' << shot.info.stage
            << '\t' << std::hex << static_cast<std::uint32_t>(status) << std::dec
            << '\t' << shot.info.stream << '\t' << shot.info.display_time
            << '\t' << shot.info.swapchain << '\t' << shot.info.capture_serial
            << '\t' << shot.info.eye << '\t' << shot.info.slice
            << '\t' << shot.info.x << '\t' << shot.info.y
            << '\t' << shot.info.width << '\t' << shot.info.height
            << '\t' << shot.description.Width << '\t' << shot.description.Height
            << '\t' << static_cast<unsigned>(shot.footprint.Footprint.Format)
            << '\t' << static_cast<unsigned>(shot.description.Format)
            << '\t' << shot.footprint.Footprint.RowPitch
            << '\t' << shot.row_bytes << '\t' << shot.bytes
            << '\t' << shot.info.scale_x << '\t' << shot.info.scale_y
            << '\t' << shot.info.jitter_x << '\t' << shot.info.jitter_y
            << '\t' << file << '\t' << static_cast<unsigned>(shot.description.Flags) << '\t' << shot.description.DepthOrArraySize << '\t' << shot.description.MipLevels << '\t' << shot.description.SampleDesc.Count << '\n';
    }
    write_aer_motion(session);
    const std::string message = "OFXR V23286 capture: " +
        session->directory.string() + "\n";
    std::ofstream summary(session->directory / L"README.txt", std::ios::binary);
    summary << "V23286 AFW/OFXR frame-slot and projection-pose audit.\n"
        << "osr_previous_native_eye is the preceding native publication of the reconstructed eye, copied from committed history. Its stream, serial and eye belong to that native frame. Compare it with the next afw_source_color for the same eye.\n"
        << "Trigger: " << (session->automatic_origin_loss ? "automatic GTA origin loss (F9)" : "F8")
        << "; capture ends after two AFW evaluations or eight XR frames.\n"
        << "NGX source, AFW inputs, OpenXR eyes, camera matrices and xr-timeline.tsv.\n"
        << "V601: afw_plugin_returned_eye -> afw_generated_eye -> afw_xr_terminal_eye.\n"
        << "xr_final_eye is the application source release BEFORE AFW.\n"
        << "V690 luke_origin_loss_color: exact frozen pair at the CRC failure, recorded immediately before release/reuse; not a guessed guide. origin_loss_crc stores original HRESULT/token per eye.\n"
        << "V685 xr_application_original: ordered D11 application-side shared image, independent of AFW history/runtime output. serial is acquired image index.\n"
        << "layer_type/layer_image/rect/quad timeline records identify the application's actual submitted layers. Original snapshots: at most one per swapchain.\n"
        << "Terminal eyes carry original publication, XR swapchain, pose interval, acquired index and fence receipts.\n"
        << "Raw images include D3D12 row padding; see manifest.tsv.\n"
        << "Max images=48, max total readback=1.25 GiB. Dropped images="
        << session->dropped_images << "\n";
    summary << "V849 NR: nr_source_color before encoding; nr_encoded_color full proxy; nr_pass1/2_color, depth, motion copied immediately BEFORE the exact model call; nr_pass1/2_output immediately AFTER success; nr_resolved_color after composition.\n"
        << "NR images join nr-evaluations.tsv by stream=handle and serial, pass identified by stage. before_sr selects PRE/POST SR. No NR rows means no model call was captured; success alone does not validate image content.\n"
        << "Separate NR reserve: max48images/768MiB, one evaluation per view, max4views. Same 128MiB per-image bound. Failures/unsupported formats/timeouts explicit in manifest.tsv. Raw bytes unmodified, row padding retained.\n"
        << "Parameter readbacks occur after the forwarder has written bindings/called model; result1 means accepted readback, not proof of semantic/model correctness.\n";
    summary << "AFW capture focus: later upstream NGX images omitted="
        << session->suppressed_upstream_images
        << "; exact consumed guides remain in afw_ngx_*_before_crop.\n";
    summary << "Hybrid AER mono-eye stages: hybrid_previous_eye / hybrid_current_eye / hybrid_generated_eye plus hybrid_same_eye_motion, hybrid_native_motion (when composed) and hybrid_guide_depth. One pair per physical eye, up to two; recorded before AER endpoint selection. hybrid_pair contracts and hybrid_motion_crop/hybrid_depth_crop timeline rows carry the exact consumed guides/crop (packed float32 xy/wh).\n";
    summary << "V576 DLSS-G stages: aligned_previous / packed_current / packed_motion / packed_depth -> ngx_generated -> composed_output.\n"
        << "One pair per stream, at most two streams. Native stage swapchain is resource identity, not XR handle.\n"
        << "native_dlssg_pair: original A/B pose/projection. native_dlssg_output_camera: B -> output-to-B quaternion, mode = output index.\n";
    summary<<"aer-motion-decisions.tsv records the exact classifier receipt and parameters. Join swapchain and release_serial to xr_final_eye in manifest.tsv when that image was captured. Adjacent and same-eye tokens identify the two tested source frames. aer-motion-probes.tsv records the in-shader inputs and errors for each of 576 probes, grouped by publication and eye. Raw RG is before scale and jitter. Native and image UVs are normalized to their respective domains. Flags: 1 loaded raw motion, 2 motion finite and in range, 4 both history UVs in range, 8 valid color samples and errors, 16 N1 vote, 32 N2 vote. Unused fields are zero. An already held decision made before F8, a missing exact history, or an unfinished GPU pass may have no probes.\n"
        <<"RDR2 Vulkan vk_color_marker_after_stamp holds only the native HDR marker bands, stacked in 8-row blocks in the same order as vk_marker_band entries in xr-timeline.tsv. For each publication, vk_marker_token contains the expected token in code, native production sequence in display_time and guide stream in detail. vk_marker_band stores the band index in code and native x/y in the high/low 32 bits of detail. In both entries serial is the publication. Match it to manifest serial and guide-contracts publication. The GPU reads the original Vulkan output after stamping, before application work resumes.\n"
        <<"V885 manual F8: separate max8 private-endpoint packets,32images/1GiB, up to1second after the AFW capture closes. fg_delivery_original is the already reconstructed real FG input; fg_delivery_interpolated is temporal frame generation, unknown remains explicit.\n"
        <<"Join manifest stream to fg-deliveries.tsv token, then fg-delivery-views.tsv token/view/slice. Images are the actual waited native target after its copy, before release. Pose/FOV/rect are the owned submitted projection. content_time and native submitted_time differ deliberately.\n"
        <<"Native End result/completed/layer_count prove acceptance only, not physical headset visibility. Pending/refused/empty remain explicit. Reused already-released targets are never read again; reference_token names an earlier captured identical generation,0 means unavailable. No new copy or CPU wait at native End.\n"
        <<"generated_index is the actual submitted output ordinal (1-based,0 for real or unavailable), not a guessed fraction. Source cycle/owner/serial permit temporal joins; missing identity stays0. V886 image_api/image_result report actual readback method and result per view. Native D3D11 uses the existing private-copy owner thread to copy waited targets to staging and Map CPU bytes before release; this adds synchronous GPU readback only during F8. D12 remains fenced readback. A layout-only D12 device never changes the native binding or supplies image contents. Capture readbacks add GPU work during F8; do not benchmark pacing inside the capture.\n";
    std::ofstream settings(session->directory / L"settings.txt", std::ios::binary);
    settings << session->settings;
    OutputDebugStringA(message.c_str());
    session->write_finished.store(true);
}

}  // namespace

bool two_frame_capture_request_origin_loss() noexcept {
    try {
        if (!bridge_flight_logger().enabled() || diagnostic_ring_enabled) return false;
        auto& state=manager();
        std::scoped_lock lock(state.mutex);
        if (state.session || state.active_frame || state.has_session) return false;
        if (state.writer.joinable()) state.writer.join();
        auto session=std::make_shared<Session>();
        session->directory=capture_directory();
        session->settings=capture_settings();
        session->automatic_origin_loss=true;
        state.session=std::move(session);
        state.has_session.store(true,std::memory_order_relaxed);
        state.pending_start=false;
        state.afw_completed_frame=false;
        state.observed_end_frames=0;
        state.active_frame.store(1,std::memory_order_release);
        return true;
    } catch (...) { return false; }
}

std::uint32_t two_frame_capture_begin_end_frame() noexcept {
    try {
        auto& state = manager();
        const auto keys=autonomous::keybinds();
        const auto chord=keys.bindings[KeybindAction::dump];
        const bool pressed=state.capture_key.pressed(chord,keybind_matches(chord,physical_key_down),keys.suspended);
        if (!bridge_flight_logger().enabled() && !bridge_flight_logger().ram_enabled() &&
            !state.has_session.load(std::memory_order_relaxed) && !state.active_frame.load(std::memory_order_relaxed)) return 0;
        std::scoped_lock lock(state.mutex);
        if (state.session && state.session->write_finished.load() &&
            state.session->safe_to_release.load()) {
            if (state.writer.joinable()) state.writer.join();
            state.session.reset();
            state.has_session.store(false,std::memory_order_relaxed);
        }
        if (!state.session && pressed && (bridge_flight_logger().enabled() || bridge_flight_logger().ram_enabled()) &&
            !diagnostic_ring_enabled) {
            if (state.writer.joinable()) state.writer.join();
            state.session = std::make_shared<Session>();
            state.session->want_deliveries=true;
            state.delivery_active.store(true,std::memory_order_release);
            state.has_session.store(true,std::memory_order_relaxed);
            state.session->directory = capture_directory();
            state.session->settings = capture_settings();
            state.pending_start = true;
            state.afw_completed_frame = false;
            state.observed_end_frames = 0;
            return 0;
        }
        return state.active_frame;
    } catch (...) {
        return 0;
    }
}

void two_frame_capture_finish_end_frame(std::uint32_t frame) noexcept {
    try {
        auto& state = manager();
        if (!frame && !state.has_session.load(std::memory_order_relaxed)) return;
        std::scoped_lock lock(state.mutex);
        if (frame == 0) {
            if (state.pending_start) {
                state.active_frame = 1;
                state.pending_start = false;
            }
            return;
        }
        if (!state.session || state.active_frame != frame) return;
        ++state.observed_end_frames;
        const bool completed = state.afw_completed_frame;
        state.afw_completed_frame = false;
        if (completed && frame == 1) {
            state.active_frame = frame + 1;
            return;
        }
        if (!completed && state.observed_end_frames < 8) return;
        state.active_frame = 0;
        const auto session = state.session;
        if(!session->want_deliveries) {
            std::scoped_lock session_lock(session->mutex);
            session->sealed = true;
        }
        state.writer = std::thread([session] {
            try {
                if(session->want_deliveries){
                    std::unique_lock lock(session->mutex);
                    session->delivery_changed.wait_for(lock,std::chrono::seconds(1),[&]{
                        return session->deliveries.size()>=kMaximumDeliveries && std::all_of(session->deliveries.begin(),session->deliveries.end(),[](const auto& d){return d.completed;});
                    });
                    session->accept_deliveries=false;manager().delivery_active.store(false,std::memory_order_release);
                    // Only CPU command recording may hold this gate. GPU
                    // completion belongs to write_session's existing fences.
                    session->delivery_changed.wait(lock,[&]{return std::none_of(session->deliveries.begin(),session->deliveries.end(),[](const auto& d){return d.recording;});});
                    session->sealed=true;
                }
                write_session(session);
            } catch (...) {
                session->safe_to_release.store(false);
                session->write_finished.store(true);
            }
        });
        // Keep the session available to a late producer submission. It is
        // retired on a later xrEndFrame only after the writer has finished.
    } catch (...) {
    }
}

void two_frame_capture_mark_afw_evaluation() noexcept {
    try {
        auto& state = manager();
        std::scoped_lock lock(state.mutex);
        if (state.session && state.active_frame != 0)
            state.afw_completed_frame = true;
    } catch (...) {
    }
}

bool two_frame_capture_active() noexcept {
    return diagnostic_ring_enabled.load(std::memory_order_relaxed) || manager().active_frame.load() != 0;
}

bool two_frame_capture_images_active() noexcept {
    return manager().active_frame.load() != 0;
}

std::shared_ptr<TwoFrameAerMotionCapture> two_frame_capture_begin_aer_motion(const TwoFrameAerMotionInfo& info) noexcept {
    if(!two_frame_capture_images_active())return {};
    try {
        auto& state=manager();
        std::scoped_lock state_lock(state.mutex);
        const auto frame=state.active_frame.load();
        if(!state.session||!frame)return {};
        auto& session=*state.session;
        std::scoped_lock lock(session.mutex);
        auto& captures=session.aer_motion;
        if(session.sealed||captures.size()>=24||std::any_of(captures.begin(),captures.end(),[&](const auto& entry){
            return entry->info.token==info.token&&entry->info.eye==info.eye;
        }))return {};
        auto entry=std::make_shared<TwoFrameAerMotionCapture>();
        entry->info=info;
        entry->frame=frame;
        captures.push_back(entry);
        return entry;
    } catch(...) {return {};}
}

void two_frame_capture_finish_aer_motion(const std::shared_ptr<TwoFrameAerMotionCapture>& entry,HRESULT status,
    const std::array<unsigned,7>& result,std::span<const std::byte> probes) noexcept {
    if(!entry)return;
    try {
        std::scoped_lock lock(entry->mutex);
        entry->result=result;
        entry->status=status;
        if(probes.size()==kAerMotionProbeCount*sizeof(TwoFrameAerMotionProbe)) {
            entry->probes.resize(kAerMotionProbeCount);
            std::memcpy(entry->probes.data(),probes.data(),probes.size());
        }
    } catch(...) {}
}

bool two_frame_capture_delivery_active() noexcept {
    return manager().delivery_active.load(std::memory_order_acquire) && bridge_flight_logger().enabled();
}
std::uint64_t two_frame_capture_claim_delivery(TwoFrameDelivery info) noexcept {
    if(!two_frame_capture_delivery_active())return 0;
    try{
        auto& state=manager();std::scoped_lock lock(state.mutex);auto session=state.session;
        if(!session)return 0;std::scoped_lock capture(session->mutex);
        if(session->sealed || !session->want_deliveries || !session->accept_deliveries || session->deliveries.size()>=kMaximumDeliveries)return 0;
        static std::atomic_uint64_t identifiers{};
        info.token=++identifiers;info.recording=true;
        session->deliveries.push_back(info);return info.token;
    }catch(...){return 0;}
}
void two_frame_capture_delivery_view(TwoFrameDeliveryView view,ID3D12Device* device,
    ID3D12GraphicsCommandList* list,ID3D12Resource* source,D3D12_RESOURCE_STATES source_state) noexcept {
    if(!view.token)return;
    try{
        std::shared_ptr<Session> session;
        {auto& state=manager();std::scoped_lock lock(state.mutex);session=state.session;}
        if(!session)return;
        TwoFrameDelivery delivery;
        {std::scoped_lock lock(session->mutex);
         const auto found=std::find_if(session->deliveries.begin(),session->deliveries.end(),[&](const auto& d){return d.token==view.token && d.recording;});
         if(session->sealed || found==session->deliveries.end() || session->delivery_views.size()>=kMaximumDeliveryImages)return;
         delivery=*found;
         if(device && list && source)view.image_api=12;
         if(!source && !view.image_api)for(auto it=session->delivery_views.rbegin();it!=session->delivery_views.rend();++it){
             if(it->virtual_chain==view.virtual_chain && it->native_chain==view.native_chain &&
                it->generation==view.generation && it->source_index==view.source_index &&
                it->native_index==view.native_index && it->slice==view.slice){
                 const auto token=it->reference_token?it->reference_token:it->token;
                 if(std::any_of(session->shots.begin(),session->shots.end(),[&](const auto& s){return s->info.stream==token && s->info.swapchain==view.virtual_chain && capture_pool(s->info.stage)==2 && s->info.slice==view.slice && SUCCEEDED(s->status);}))view.reference_token=token;
                 break;
             }
         }
         session->delivery_views.push_back(view);
        }
        if(!device || !list || !source)return; // already released/unsupported; explicit metadata only
        TwoFrameImageInfo info;info.stage=delivery.kind==0?"fg_delivery_original":delivery.kind==1?"fg_delivery_interpolated":"fg_delivery_unknown";
        info.stream=view.token;info.capture_serial=delivery.packet;info.display_time=delivery.content_time;
        info.swapchain=view.virtual_chain;info.eye=view.view<2?static_cast<int>(view.view):-1;info.slice=view.slice;
        info.x=view.rect[0];info.y=view.rect[1];info.width=view.rect[2];info.height=view.rect[3];
        auto shot=prepare_shot(session,0,info,device,source);
        if(shot){record_copy(*shot,list,source,source_state);
            if(SUCCEEDED(shot->status))shot->producer_list=list;}
        {std::scoped_lock lock(session->mutex);for(auto& v:session->delivery_views)
            if(v.token==view.token && v.layer==view.layer && v.view==view.view)v.image_result=shot?shot->status:E_OUTOFMEMORY;}
    }catch(...){}
}
void two_frame_capture_delivery_view_d3d11(TwoFrameDeliveryView view,
    ID3D11DeviceContext* context,ID3D11Texture2D* source) noexcept {
    if(!view.token)return;
    view.image_api=context && source?11:0;
    two_frame_capture_delivery_view(view,nullptr,nullptr,nullptr,D3D12_RESOURCE_STATE_COMMON);
    if(!view.image_api)return;
    try {
        std::shared_ptr<Session> session;
        {auto& state=manager();std::scoped_lock lock(state.mutex);session=state.session;}
        if(!session)return;TwoFrameDelivery delivery;
        {std::scoped_lock lock(session->mutex);
         const auto found=std::find_if(session->deliveries.begin(),session->deliveries.end(),[&](const auto& d){return d.token==view.token && d.recording;});
         if(session->sealed || found==session->deliveries.end() ||
            std::none_of(session->delivery_views.begin(),session->delivery_views.end(),[&](const auto& v){return v.token==view.token && v.layer==view.layer && v.view==view.view && v.image_api==11;}))return;
         delivery=*found;}
        TwoFrameImageInfo info;info.stage=delivery.kind==0?"fg_delivery_original":delivery.kind==1?"fg_delivery_interpolated":"fg_delivery_unknown";
        info.stream=view.token;info.capture_serial=delivery.packet;info.display_time=delivery.content_time;
        info.swapchain=view.virtual_chain;info.eye=view.view<2?static_cast<int>(view.view):-1;info.slice=view.slice;
        info.x=view.rect[0];info.y=view.rect[1];info.width=view.rect[2];info.height=view.rect[3];
        const auto result=two_frame_capture_record_d3d11(info,nullptr,context,source);
        {std::scoped_lock lock(session->mutex);for(auto& v:session->delivery_views)
            if(v.token==view.token && v.layer==view.layer && v.view==view.view)v.image_result=result;}
    }catch(...){}
}
void two_frame_capture_finish_delivery_copy(std::uint64_t token,HRESULT result) noexcept {
    if(!token)return;
    try{
        std::shared_ptr<Session> session;{auto& state=manager();std::scoped_lock lock(state.mutex);session=state.session;}
        if(!session)return;std::scoped_lock lock(session->mutex);
        for(auto& d:session->deliveries)if(d.token==token){d.recording=false;d.copy_result=result;}
        if(FAILED(result))for(auto& s:session->shots)if(s->info.stream==token && capture_pool(s->info.stage)==2 && !s->fence)s->status=result;
        session->delivery_changed.notify_all();
    }catch(...){}
}
void two_frame_capture_complete_delivery(std::uint64_t token,std::int32_t result,std::uint32_t layers,
    std::int64_t submitted,std::int64_t entered,std::int64_t returned,bool confirmed) noexcept {
    if(!token)return;
    try{
        std::shared_ptr<Session> session;{auto& state=manager();std::scoped_lock lock(state.mutex);session=state.session;}
        if(!session)return;std::scoped_lock lock(session->mutex);
        if(session->sealed)return;
        for(auto& d:session->deliveries)if(d.token==token && !d.completed){d.completed=true;d.result=result;d.layer_count=layers;d.submitted_time=submitted;d.entered_ns=entered;d.returned_ns=returned;d.confirmed=confirmed;}
        session->delivery_changed.notify_all();
    }catch(...){}
}

std::uint64_t two_frame_capture_claim_nr(std::uint64_t handle) noexcept {
    if(!handle || !two_frame_capture_images_active())return 0;
    try {
        auto& state=manager();std::scoped_lock lock(state.mutex);
        if(!state.session || !state.active_frame)return 0;
        auto& s=*state.session;std::scoped_lock session_lock(s.mutex);
        if(s.sealed || s.automatic_origin_loss || s.nr_handles.size()>=4 || std::find(s.nr_handles.begin(),s.nr_handles.end(),handle)!=s.nr_handles.end())return 0;
        s.nr_handles.push_back(handle);return s.nr_handles.size();
    }catch(...){return 0;}
}
void two_frame_capture_nr_evaluation(const TwoFrameNrEvaluation& info) noexcept {
    if(!info.serial || !two_frame_capture_images_active())return;
    try {
        auto& state=manager();std::scoped_lock lock(state.mutex);
        if(!state.session || !state.active_frame)return;
        auto& s=*state.session;std::scoped_lock session_lock(s.mutex);
        if(s.sealed || s.nr_evaluations.size()>=8)return;
        auto value=info;value.frame=state.active_frame;s.nr_evaluations.push_back(value);
    }catch(...){}
}

bool two_frame_capture_claim_uevr_history() noexcept {
    if (!two_frame_capture_images_active()) return false;
    try {
        auto& state = manager();
        std::scoped_lock lock(state.mutex);
        if (!state.session || !state.active_frame) return false;
        std::scoped_lock session_lock(state.session->mutex);
        if (state.session->sealed || state.session->automatic_origin_loss || state.session->uevr_history_claimed) return false;
        state.session->uevr_history_claimed = true;
        return true;
    } catch (...) { return false; }
}

bool two_frame_capture_claim_application(std::uint64_t swapchain) noexcept {
    if (!swapchain || !two_frame_capture_images_active()) return false;
    try {
        auto& state=manager();std::scoped_lock lock(state.mutex);
        if (!state.session || !state.active_frame) return false;
        std::scoped_lock session_lock(state.session->mutex);
        auto& handles=state.session->application_swapchains;
        if(state.session->sealed || handles.size()>=8 ||
            std::find(handles.begin(),handles.end(),swapchain)!=handles.end())return false;
        handles.push_back(swapchain);return true;
    } catch (...) { return false; }
}

bool two_frame_capture_claim_dlssg_pair(std::uint64_t stream) noexcept {
    if (!two_frame_capture_images_active()) return false;
    try {
        auto& state = manager();
        std::scoped_lock lock(state.mutex);
        if (!state.active_frame || !state.session) return false;
        std::scoped_lock session_lock(state.session->mutex);
        auto& streams = state.session->dlssg_streams;
        if (state.session->sealed || streams.size() >= 2 ||
            std::find(streams.begin(), streams.end(), stream) != streams.end()) return false;
        streams.push_back(stream);
        return true;
    } catch (...) { return false; }
}

void two_frame_capture_timeline(
    const char* stream,
    std::int64_t code,
    std::uint64_t serial,
    std::uint64_t display_time,
    std::uint64_t detail) noexcept {
    if (stream == nullptr) return;
    if(diagnostic_ring_enabled) {
        diagnostic_ring_record("{\"kind\":\"afw_timeline\",\"qpc\":"+std::to_string(diagnostic_ring_qpc())+
            ",\"stream\":\""+stream+"\",\"code\":"+std::to_string(code)+",\"serial\":"+std::to_string(serial)+
            ",\"display_time\":"+std::to_string(display_time)+",\"detail\":"+std::to_string(detail)+"}");
    }
    try {
        auto& state = manager();
        std::scoped_lock lock(state.mutex);
        const std::uint32_t frame = state.active_frame.load();
        if (!frame || !state.session) return;
        std::scoped_lock session_lock(state.session->mutex);
        if (!state.session->sealed && state.session->timeline.size() < 512) {
            state.session->timeline.push_back({
                frame, stream, code, serial, display_time, detail});
        }
    } catch (...) {
    }
}

void two_frame_capture_native_dlssg_evaluation(const TwoFrameNativeDlssgEvaluation& info) noexcept {
    auto& value=manager();const auto frame=value.active_frame.load(std::memory_order_relaxed);
    if(!frame)return;
    std::shared_ptr<Session> session;
    {std::scoped_lock lock(value.mutex);session=value.session;}
    if(!session)return;
    try {
        std::scoped_lock lock(session->mutex);
        if(session->sealed || session->native_dlssg_evaluations.size()>=16)return;
        auto copy=info;copy.frame=frame;session->native_dlssg_evaluations.push_back(copy);
    } catch (...) {} // An optional F8 observer cannot fail generation.
}

void two_frame_capture_guide_contract(
    const TwoFrameGuideContract& info) noexcept {
    if (!info.stage) return;
    if(diagnostic_ring_enabled) {
        try {
            const auto& c=info;std::ostringstream row;row<<std::setprecision(9);
            row<<"{\"kind\":\"afw_contract\",\"qpc\":"<<diagnostic_ring_qpc()<<",\"stage\":\""<<c.stage
               <<"\",\"stream\":"<<c.stream<<",\"publication\":"<<c.publication<<",\"serial\":"<<c.serial
               <<",\"previous_serial\":"<<c.previous_serial<<",\"source_eye\":"<<c.source_eye<<",\"destination_eye\":"<<c.destination_eye
               <<",\"mode\":"<<c.mode<<",\"debug\":"<<c.debug<<",\"motion_vectors_type\":"<<c.motion_vectors_type;
            const auto array=[&](const char* key,const auto& values){row<<",\""<<key<<"\":[";bool first=true;for(auto value:values){if(!first)row<<',';first=false;row<<value;}row<<']';};
            array("source_pose",c.source_pose);array("destination_pose",c.destination_pose);
            array("source_orientation",c.source_orientation);array("destination_orientation",c.destination_orientation);
            array("source_world_to_view",c.source_world_to_view);array("destination_world_to_view",c.destination_world_to_view);
            array("source_view_to_clip",c.source_view_to_clip);array("destination_view_to_clip",c.destination_view_to_clip);
            array("native_clip_to_opposite",c.native_clip_to_opposite);array("native_clip_to_same",c.native_clip_to_same);
            row<<",\"motion_temporal_valid\":"<<c.motion_temporal_valid<<",\"camera_forward_sign\":"<<c.camera_forward_sign<<'}';
            diagnostic_ring_record(row.str());
        }catch(...){}
    }
    try {
        auto& state = manager();
        std::scoped_lock lock(state.mutex);
        const auto frame = state.active_frame.load();
        if (!frame || !state.session) return;
        std::scoped_lock session_lock(state.session->mutex);
        if (!state.session->sealed && state.session->contracts.size() < 32)
            state.session->contracts.push_back({info, frame});
    } catch (...) {
    }
}

void two_frame_capture_note(
    const TwoFrameImageInfo& info, HRESULT status) noexcept {
    if (!info.stage || SUCCEEDED(status)) return;
    try {
        std::shared_ptr<Session> session;
        std::uint32_t frame{};
        {
            auto& state = manager();
            std::scoped_lock lock(state.mutex);
            session = state.session;
            frame = state.active_frame;
        }
        if (!session || !frame) return;
        auto shot = std::make_shared<Shot>();
        shot->info = info;
        shot->frame = frame;
        shot->status = status;
        std::scoped_lock lock(session->mutex);
        const auto pool=capture_pool(info.stage);
        if (!session->sealed && std::count_if(session->shots.begin(),session->shots.end(),[&](const auto& existing){
                return capture_pool(existing->info.stage)==pool;
            }) < kCaptureImageLimits[pool])
            session->shots.push_back(std::move(shot));
        else
            ++session->dropped_images;
    } catch (...) {
    }
}

void two_frame_capture_record_ng_x(
    const TwoFrameImageInfo& info, ID3D12Device* device,
    ID3D12GraphicsCommandList* list, ID3D12Resource* source,
    D3D12_RESOURCE_STATES source_state) noexcept {
    try {
        std::shared_ptr<Session> session;
        std::uint32_t frame{};
        {
            auto& state = manager();
            std::scoped_lock lock(state.mutex);
            session = state.session;
            frame = state.active_frame;
        }
        if (!session || !frame || !list) return;
        auto shot = prepare_shot(session, frame, info, device, source);
        if (!shot) return;
        record_copy(*shot, list, source, source_state);
        std::scoped_lock lock(session->mutex);
        if (SUCCEEDED(shot->status)) shot->producer_list = list;
    } catch (...) {
    }
}

HRESULT two_frame_capture_record_d3d11(const TwoFrameImageInfo& info,
    ID3D12Device* footprint_device,ID3D11DeviceContext* context,ID3D11Texture2D* source) noexcept {
    const bool delivery=info.stage && std::string_view(info.stage).starts_with("fg_delivery_");
    if (!two_frame_capture_images_active() && !delivery) return S_FALSE;
    try {
        if (!context||!source) return E_INVALIDARG;
        std::shared_ptr<Session> session;std::uint32_t frame{};
        {auto& state=manager();std::scoped_lock lock(state.mutex);session=state.session;frame=state.active_frame;}
        if(!session || (!frame && !delivery))return S_FALSE;
        if(delivery){std::scoped_lock lock(session->mutex);
            if(session->sealed || std::none_of(session->deliveries.begin(),session->deliveries.end(),[&](const auto& d){return d.token==info.stream && d.recording;}))return S_FALSE;
            frame=0;}
        ComPtr<ID3D11Device> owner,context_device;source->GetDevice(&owner);context->GetDevice(&context_device);
        ComPtr<IUnknown> oi,ci;
        if(!owner||!context_device||FAILED(owner.As(&oi))||FAILED(context_device.As(&ci))||oi.Get()!=ci.Get())return E_INVALIDARG;
        ComPtr<ID3D12Device> layout_device=footprint_device;
        if(!layout_device && delivery){
            {std::scoped_lock lock(session->mutex);layout_device=session->footprint_device;}
            if(!layout_device){
                ComPtr<IDXGIDevice> dxgi;ComPtr<IDXGIAdapter> adapter;
                HRESULT result=owner.As(&dxgi);if(SUCCEEDED(result))result=dxgi->GetAdapter(&adapter);
                if(SUCCEEDED(result))result=D3D12CreateDevice(adapter.Get(),D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&layout_device));
                if(FAILED(result))return result;
                {std::scoped_lock lock(session->mutex);if(!session->footprint_device)session->footprint_device=layout_device;}
            }
        }
        if(!layout_device)return E_INVALIDARG;
        D3D11_TEXTURE2D_DESC desc{};source->GetDesc(&desc);
        if(desc.SampleDesc.Count!=1||info.slice>=desc.ArraySize||!desc.MipLevels)return E_INVALIDARG;
        D3D12_RESOURCE_DESC converted{};converted.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        converted.Width=desc.Width;converted.Height=desc.Height;converted.DepthOrArraySize=static_cast<UINT16>(desc.ArraySize);
        converted.MipLevels=static_cast<UINT16>(desc.MipLevels);converted.Format=desc.Format;converted.SampleDesc.Count=1;
        auto shot=prepare_shot(session,frame,info,layout_device.Get(),nullptr,&converted);
        if(!shot)return E_OUTOFMEMORY;if(FAILED(shot->status))return shot->status;
        auto staging_desc=desc;staging_desc.MipLevels=staging_desc.ArraySize=1;
        staging_desc.Usage=D3D11_USAGE_STAGING;staging_desc.BindFlags=staging_desc.MiscFlags=0;
        staging_desc.CPUAccessFlags=D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;HRESULT result=owner->CreateTexture2D(&staging_desc,nullptr,&staging);
        if(SUCCEEDED(result)) {
            context->CopySubresourceRegion(staging.Get(),0,0,0,0,source,info.slice*desc.MipLevels,nullptr);
            D3D11_MAPPED_SUBRESOURCE mapped{};result=context->Map(staging.Get(),0,D3D11_MAP_READ,0,&mapped);
            if(SUCCEEDED(result)) {
                if(!mapped.pData||mapped.RowPitch<shot->row_bytes)result=E_INVALIDARG;
                else for(UINT y=0;y<desc.Height;++y)
                    std::memcpy(shot->cpu_pixels.data()+shot->footprint.Offset+y*shot->footprint.Footprint.RowPitch,
                        static_cast<const std::byte*>(mapped.pData)+y*mapped.RowPitch,static_cast<std::size_t>(shot->row_bytes));
                context->Unmap(staging.Get(),0);
            }
        }
        {std::scoped_lock lock(session->mutex);shot->status=result;shot->cpu_ready=SUCCEEDED(result);}
        return result;
    } catch(...) {return E_FAIL;}
}

HRESULT two_frame_capture_record_queue(
    const TwoFrameImageInfo& info, ID3D12Device* device,
    ID3D12CommandQueue* queue, ID3D12Resource* source,
    D3D12_RESOURCE_STATES source_state) noexcept {
    try {
        std::shared_ptr<Session> session;
        std::uint32_t frame{};
        {
            auto& state = manager();
            std::scoped_lock lock(state.mutex);
            session = state.session;
            frame = state.active_frame;
        }
        if (!session || !frame) return S_FALSE;
        if (!device || !queue || !source) return E_INVALIDARG;
        auto shot = prepare_shot(session, frame, info, device, source);
        if (!shot) return E_OUTOFMEMORY;
        if (FAILED(shot->status)) return shot->status;
        shot->status = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
            IID_PPV_ARGS(shot->owned_allocator.GetAddressOf()));
        ComPtr<ID3D12GraphicsCommandList> list;
        if (SUCCEEDED(shot->status))
            shot->status = device->CreateCommandList(queue->GetDesc().NodeMask,
                D3D12_COMMAND_LIST_TYPE_DIRECT, shot->owned_allocator.Get(), nullptr,
                IID_PPV_ARGS(list.GetAddressOf()));
        if (SUCCEEDED(shot->status)) {
            record_copy(*shot, list.Get(), source, source_state);
            const HRESULT closed = list->Close();
            if (SUCCEEDED(shot->status)) shot->status = closed;
        }
        // Provision completion before submitting; a failed allocation must
        // never strand a diagnostic list whose allocator is released early.
        if (SUCCEEDED(shot->status))
            shot->status = device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                IID_PPV_ARGS(shot->fence.GetAddressOf()));
        if (FAILED(shot->status)) return shot->status;
        shot->producer_list = list;
        ID3D12CommandList* lists[]{list.Get()};
        queue->ExecuteCommandLists(1, lists);
        shot->status = queue->Signal(shot->fence.Get(), 1);
        if (SUCCEEDED(shot->status)) shot->fence_value = 1;
        else session->safe_to_release.store(false);
        // The retained list is owned, not awaiting an intercepted submission.
        // Keep it until session retirement alongside its allocator.
        return shot->status;
    } catch (...) {
        return E_FAIL;
    }
}

void two_frame_capture_submission(
    ID3D12CommandQueue* queue, std::uint32_t count,
    ID3D12CommandList* const* lists) noexcept {
    if (!queue || !lists || count == 0) return;
    if (!manager().has_session.load(std::memory_order_relaxed) && !manager().active_frame.load(std::memory_order_relaxed)) return;
    try {
        std::shared_ptr<Session> session;
        {
            auto& state = manager();
            std::scoped_lock lock(state.mutex);
            session = state.session;
        }
        if (!session) return;
        std::scoped_lock lock(session->mutex);
        for (const auto& shot : session->shots) {
            if (!shot->producer_list || FAILED(shot->status) || shot->fence) continue;
            const auto producer = identity(shot->producer_list.Get());
            bool match = false;
            for (std::uint32_t index = 0; index < count; ++index) {
                if (producer && producer.Get() == identity(lists[index]).Get()) {
                    match = true;
                    break;
                }
            }
            if (!match) continue;
            ComPtr<ID3D12Device> device;
            shot->status = queue->GetDevice(IID_PPV_ARGS(device.GetAddressOf()));
            if (SUCCEEDED(shot->status))
                shot->status = device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                    IID_PPV_ARGS(shot->fence.GetAddressOf()));
            if (SUCCEEDED(shot->status))
                shot->status = queue->Signal(shot->fence.Get(), 1);
            if (SUCCEEDED(shot->status)) shot->fence_value = 1;
            else session->safe_to_release.store(false);
            shot->producer_list.Reset();
        }
    } catch (...) {
    }
}

void two_frame_capture_abandon_list(ID3D12CommandList* list,HRESULT status) noexcept {
    if(!list||SUCCEEDED(status))return;
    try {
        auto& state=manager();
        std::scoped_lock lock(state.mutex);
        if(!state.session)return;
        std::scoped_lock capture(state.session->mutex);
        for(const auto& shot:state.session->shots)if(shot->producer_list.Get()==list&&!shot->fence) {
            shot->status=status;
            shot->producer_list.Reset();
        }
    } catch (...) {}
}

void two_frame_capture_annotate_projection(
    std::uint32_t frame, std::uint64_t swapchain,
    std::uint64_t capture_serial, std::uint64_t display_time,
    std::int32_t eye, std::uint32_t slice,
    std::uint32_t x, std::uint32_t y,
    std::uint32_t width, std::uint32_t height) noexcept {
    try {
        std::shared_ptr<Session> session;
        {
            auto& state = manager();
            std::scoped_lock lock(state.mutex);
            session = state.session;
        }
        if (!session) return;
        std::scoped_lock lock(session->mutex);
        for (const auto& shot : session->shots) {
            if (shot->frame != frame ||
                shot->info.swapchain != swapchain ||
                shot->info.capture_serial != capture_serial ||
                std::string_view(shot->info.stage) != "xr_final_eye") continue;
            shot->info.display_time = display_time;
            shot->info.eye = eye;
            shot->info.slice = slice;
            shot->info.x = x;
            shot->info.y = y;
            shot->info.width = width;
            shot->info.height = height;
        }
    } catch (...) {
    }
}
}  // namespace xrfg
