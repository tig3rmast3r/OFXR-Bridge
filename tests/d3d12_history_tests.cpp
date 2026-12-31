#include "xrfg/fsr_guide_geometry.hpp"
#include "xrfg/luke_aer_guide_geometry.hpp"
#include "xrfg/uevr_aer_guide_geometry.hpp"
#include "xrfg/uevr_osr.hpp"
#include "xrfg/luke_execution_owner.hpp"
#include "xrfg/luke_producer_probe.hpp"
#include "xrfg/d3d12_history.hpp"
#include "xrfg/d3d12_rife.hpp"
#include <thread>
#include "xrfg/d3d11_dlss_guides.hpp"
#include "xrfg/bridge_flight_logger.hpp"
#include "xrfg/dlss_motion_vectors.hpp"
#include "xrfg/luke_color_origin.hpp"
#include "xrfg/luke_origin_continuity.hpp"
#include "xrfg/eye_guide_binding.hpp"
#include "xrfg/d3d12_native_binding.hpp"
#include "xrfg/d3d12_native_dlssg.hpp"
// Private test session; no keyboard input or shipping test control.
#include "../src/common/two_frame_capture.cpp"
#include "xrfg/d3d12_guide_composer.hpp"
#include <filesystem>
#include <fstream>
#include <functional>
#include "xrfg/d3d12_frame_synthesizer.hpp"
#include "xrfg/autonomous_control.hpp"
#include "../src/d3d12/d3d12_fsr_frame_generator.hpp"

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#ifdef XRFG_NATIVE_DLSSG
#include <nvsdk_ngx_helpers_dlssg_d3d.h>
#include "xrfg/ngx_owned_parameters.hpp"
#endif

#include <algorithm>
#include <atomic>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <future>
#include <iostream>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;

constexpr UINT kWidth = 7;
constexpr UINT kHeight = 3;
constexpr UINT kEyeCount = 2;
constexpr UINT kBytesPerPixel = 4;
constexpr DXGI_FORMAT kFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT;

using StereoPattern = std::array<std::vector<std::uint8_t>, kEyeCount>;
using RgbaBytes = std::array<std::uint8_t, kBytesPerPixel>;
using ReprojectionViews =
    std::array<xrfg::D3D12ReprojectionView, kEyeCount>;

[[noreturn]] void fail(const std::string& message) {
    throw std::runtime_error(message);
}

void require(bool condition, const std::string& message) {
    if (!condition) {
        fail(message);
    }
}

void require_hresult(HRESULT result, const char* operation) {
    if (FAILED(result)) {
        fail(std::string(operation) + " failed with HRESULT " +
             std::to_string(static_cast<std::int32_t>(result)));
    }
}

[[nodiscard]] bool operation_succeeded(HRESULT result) noexcept {
    return SUCCEEDED(result);
}

void require_frame_start_gate(
    xrfg::D3D12FrameSynthesizer& synthesizer,
    const std::string& label) {
    const HRESULT result = synthesizer.wait_for_previous_submission(500);
    require(
        operation_succeeded(result),
        label + " failed with HRESULT " +
            std::to_string(static_cast<std::int32_t>(result)));
}

[[nodiscard]] D3D12_HEAP_PROPERTIES heap_properties(D3D12_HEAP_TYPE type) noexcept {
    D3D12_HEAP_PROPERTIES properties{};
    properties.Type = type;
    properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_UNKNOWN;
    properties.MemoryPoolPreference = D3D12_MEMORY_POOL_UNKNOWN;
    properties.CreationNodeMask = 1;
    properties.VisibleNodeMask = 1;
    return properties;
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

[[nodiscard]] bool same_description(
    const D3D12_RESOURCE_DESC& left,
    const D3D12_RESOURCE_DESC& right) noexcept {
    return left.Dimension == right.Dimension &&
           left.Alignment == right.Alignment &&
           left.Width == right.Width &&
           left.Height == right.Height &&
           left.DepthOrArraySize == right.DepthOrArraySize &&
           left.MipLevels == right.MipLevels &&
           left.Format == right.Format &&
           left.SampleDesc.Count == right.SampleDesc.Count &&
           left.SampleDesc.Quality == right.SampleDesc.Quality &&
           left.Layout == right.Layout &&
           left.Flags == right.Flags;
}

class D3D12WarpFixture final {
public:
    explicit D3D12WarpFixture(bool use_nvidia_hardware = false) {
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(debug_.GetAddressOf())))) {
            debug_->EnableDebugLayer();
            debug_enabled_ = true;
        }

        UINT factory_flags = debug_enabled_ ? DXGI_CREATE_FACTORY_DEBUG : 0;
        HRESULT factory_result =
            CreateDXGIFactory2(factory_flags, IID_PPV_ARGS(factory_.GetAddressOf()));
        if (FAILED(factory_result) && factory_flags != 0) {
            factory_.Reset();
            factory_flags = 0;
            factory_result =
                CreateDXGIFactory2(factory_flags, IID_PPV_ARGS(factory_.GetAddressOf()));
        }
        require_hresult(factory_result, "CreateDXGIFactory2");

        if (use_nvidia_hardware) {
            for (UINT index = 0;; ++index) {
                ComPtr<IDXGIAdapter1> candidate;
                const HRESULT enumeration = factory_->EnumAdapterByGpuPreference(
                    index,
                    DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE,
                    IID_PPV_ARGS(candidate.GetAddressOf()));
                if (enumeration == DXGI_ERROR_NOT_FOUND) {
                    break;
                }
                require_hresult(
                    enumeration,
                    "IDXGIFactory6::EnumAdapterByGpuPreference");
                DXGI_ADAPTER_DESC1 description{};
                require_hresult(candidate->GetDesc1(&description), "IDXGIAdapter1::GetDesc1");
                if (description.VendorId == 0x10deU &&
                    (description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) == 0) {
                    adapter_ = candidate;
                    break;
                }
            }
            require(adapter_ != nullptr, "no NVIDIA hardware adapter found");
        } else {
            require_hresult(
                factory_->EnumWarpAdapter(IID_PPV_ARGS(adapter_.GetAddressOf())),
                "IDXGIFactory::EnumWarpAdapter");
        }
        require_hresult(
            D3D12CreateDevice(
                adapter_.Get(),
                use_nvidia_hardware
                    ? D3D_FEATURE_LEVEL_12_0
                    : D3D_FEATURE_LEVEL_11_0,
                IID_PPV_ARGS(device_.GetAddressOf())),
            use_nvidia_hardware
                ? "D3D12CreateDevice(NVIDIA)"
                : "D3D12CreateDevice(WARP)");

        D3D12_COMMAND_QUEUE_DESC queue_description{};
        queue_description.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        queue_description.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        queue_description.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
        queue_description.NodeMask = 0;
        require_hresult(
            device_->CreateCommandQueue(
                &queue_description,
                IID_PPV_ARGS(queue_.GetAddressOf())),
            "ID3D12Device::CreateCommandQueue");
        require_hresult(
            device_->CreateFence(
                0,
                D3D12_FENCE_FLAG_NONE,
                IID_PPV_ARGS(fence_.GetAddressOf())),
            "ID3D12Device::CreateFence");

        fence_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        require(fence_event_ != nullptr, "CreateEventW failed");

        if (debug_enabled_) {
            (void)device_.As(&info_queue_);
            if (info_queue_ != nullptr) {
                info_queue_->ClearStoredMessages();
            }
        }
    }

    ~D3D12WarpFixture() {
        if (fence_event_ != nullptr) {
            CloseHandle(fence_event_);
        }
    }

    D3D12WarpFixture(const D3D12WarpFixture&) = delete;
    D3D12WarpFixture& operator=(const D3D12WarpFixture&) = delete;

    [[nodiscard]] ID3D12Device* device() const noexcept {
        return device_.Get();
    }

    [[nodiscard]] ID3D12CommandQueue* queue() const noexcept {
        return queue_.Get();
    }

    [[nodiscard]] ID3D12Fence* completion_fence() const noexcept { return fence_.Get(); }
    [[nodiscard]] std::uint64_t last_submitted_value() const noexcept { return next_fence_value_ - 1; }

    template <typename Recorder>
    void execute_and_wait(Recorder&& recorder,bool report_submission=true,ID3D12CommandQueue* override_queue=nullptr) {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> command_list;
        require_hresult(
            device_->CreateCommandAllocator(
                D3D12_COMMAND_LIST_TYPE_DIRECT,
                IID_PPV_ARGS(allocator.GetAddressOf())),
            "ID3D12Device::CreateCommandAllocator");
        require_hresult(
            device_->CreateCommandList(
                0,
                D3D12_COMMAND_LIST_TYPE_DIRECT,
                allocator.Get(),
                nullptr,
                IID_PPV_ARGS(command_list.GetAddressOf())),
            "ID3D12Device::CreateCommandList");

        recorder(command_list.Get());
        require_hresult(command_list->Close(), "ID3D12GraphicsCommandList::Close");
        ID3D12CommandList* command_lists[] = {command_list.Get()};
        auto* executing=override_queue?override_queue:queue_.Get();
        executing->ExecuteCommandLists(1, command_lists);
        if(report_submission)xrfg::report_dlss_motion_vector_submission(executing,1,command_lists);

        const std::uint64_t fence_value = next_fence_value_++;
        require_hresult(executing->Signal(fence_.Get(), fence_value), "ID3D12CommandQueue::Signal");
        wait_for_fence(fence_.Get(), fence_value);
    }

    void wait_for_fence(ID3D12Fence* fence, std::uint64_t value) {
        require(fence != nullptr, "cannot wait on a null fence");
        const std::uint64_t completed = fence->GetCompletedValue();
        require(
            completed != std::numeric_limits<std::uint64_t>::max(),
            "D3D12 fence reports device removal");
        if (completed >= value) {
            return;
        }

        require_hresult(
            fence->SetEventOnCompletion(value, fence_event_),
            "ID3D12Fence::SetEventOnCompletion");
        require(
            WaitForSingleObject(fence_event_, 10'000) == WAIT_OBJECT_0,
            "timed out waiting for WARP command completion");
        require(
            fence->GetCompletedValue() >= value,
            "D3D12 fence event fired before the requested value completed");
    }

    void require_no_debug_errors() const {
        if (!debug_enabled_ || info_queue_ == nullptr) {
            return;
        }

        const std::uint64_t message_count =
            info_queue_->GetNumStoredMessagesAllowedByRetrievalFilter();
        for (std::uint64_t index = 0; index < message_count; ++index) {
            SIZE_T message_size = 0;
            require_hresult(
                info_queue_->GetMessage(index, nullptr, &message_size),
                "ID3D12InfoQueue::GetMessage(size)");
            std::vector<std::byte> storage(message_size);
            auto* message = reinterpret_cast<D3D12_MESSAGE*>(storage.data());
            require_hresult(
                info_queue_->GetMessage(index, message, &message_size),
                "ID3D12InfoQueue::GetMessage");
            if (message->Severity == D3D12_MESSAGE_SEVERITY_ERROR ||
                message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION) {
                fail(std::string("D3D12 debug-layer error: ") +
                     (message->pDescription == nullptr ? "<no description>"
                                                       : message->pDescription));
            }
        }
    }

private:
    ComPtr<ID3D12Debug> debug_;
    ComPtr<IDXGIFactory6> factory_;
    ComPtr<IDXGIAdapter1> adapter_;
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<ID3D12Fence> fence_;
    ComPtr<ID3D12InfoQueue> info_queue_;
    HANDLE fence_event_{};
    std::uint64_t next_fence_value_{1};
    bool debug_enabled_{};
};

[[nodiscard]] D3D12_RESOURCE_DESC stereo_texture_description(
    UINT width = kWidth,
    UINT height = kHeight) noexcept {
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    description.Alignment = 0;
    description.Width = width;
    description.Height = height;
    description.DepthOrArraySize = static_cast<UINT16>(kEyeCount);
    description.MipLevels = 1;
    description.Format = kFormat;
    description.SampleDesc.Count = 1;
    description.SampleDesc.Quality = 0;
    description.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    description.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    return description;
}

[[nodiscard]] ComPtr<ID3D12Resource> create_source_texture(
    D3D12WarpFixture& fixture,
    UINT width = kWidth,
    UINT height = kHeight,
    DXGI_FORMAT format = kFormat) {
    const D3D12_HEAP_PROPERTIES properties = heap_properties(D3D12_HEAP_TYPE_DEFAULT);
    D3D12_RESOURCE_DESC description = stereo_texture_description(width, height);
    description.Format = format;
    ComPtr<ID3D12Resource> texture;
    require_hresult(
        fixture.device()->CreateCommittedResource(
            &properties,
            D3D12_HEAP_FLAG_NONE,
            &description,
            D3D12_RESOURCE_STATE_RENDER_TARGET,
            nullptr,
            IID_PPV_ARGS(texture.GetAddressOf())),
        "ID3D12Device::CreateCommittedResource(source texture)");
    return texture;
}

[[nodiscard]] ComPtr<ID3D12Resource> create_buffer(
    D3D12WarpFixture& fixture,
    D3D12_HEAP_TYPE heap_type,
    std::uint64_t size,
    D3D12_RESOURCE_STATES initial_state);

[[nodiscard]] ComPtr<ID3D12Resource> create_single_slice_texture(
    D3D12WarpFixture& fixture,
    UINT width,
    UINT height) {
    D3D12_RESOURCE_DESC description = stereo_texture_description(width, height);
    description.DepthOrArraySize = 1;
    const D3D12_HEAP_PROPERTIES properties =
        heap_properties(D3D12_HEAP_TYPE_DEFAULT);
    ComPtr<ID3D12Resource> texture;
    require_hresult(
        fixture.device()->CreateCommittedResource(
            &properties,
            D3D12_HEAP_FLAG_NONE,
            &description,
            D3D12_RESOURCE_STATE_RENDER_TARGET,
            nullptr,
            IID_PPV_ARGS(texture.GetAddressOf())),
        "ID3D12Device::CreateCommittedResource(single-slice texture)");
    return texture;
}

void test_fsr_generated_array_follows_color_extent(
    D3D12WarpFixture& fixture) {
    auto color = create_single_slice_texture(fixture, 11, 10);
    auto depth = create_single_slice_texture(fixture, 6, 5);
    auto motion = create_single_slice_texture(fixture, 6, 5);
    xrfg::D3D12FsrEyeInput input{};
    input.color = color.Get();
    input.color_rect = {0, 0, 11, 10};
    input.depth = depth.Get();
    input.depth_rect = {0, 0, 6, 5};
    input.motion_vectors = motion.Get();
    input.motion_rect = {0, 0, 6, 5};

    D3D12_RESOURCE_DESC destination = color->GetDesc();
    destination.Width = 9;
    destination.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_RESOURCE_DESC generated{};
    require(
        xrfg::fsr_generated_array_description(
            destination, std::span<const xrfg::D3D12FsrEyeInput>(&input, 1),
            &generated),
        "FSR generated-array description rejected a valid larger colour");
    require(
        generated.Width == 11 && generated.Height == 10,
        "FSR generated array retained the smaller OpenXR destination extent");
    require(
        generated.DepthOrArraySize == destination.DepthOrArraySize &&
            generated.Format == destination.Format &&
            generated.Flags == D3D12_RESOURCE_FLAG_NONE,
        "FSR generated array changed its slice, format, or flags contract");
}

void test_fsr_temporal_continuity(D3D12WarpFixture& fixture) {
    const auto texture = [&](DXGI_FORMAT format) {
        auto desc = stereo_texture_description(64, 64);
        desc.DepthOrArraySize = 1;
        desc.Format = format;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        const auto heap = heap_properties(D3D12_HEAP_TYPE_DEFAULT);
        ComPtr<ID3D12Resource> resource;
        require_hresult(fixture.device()->CreateCommittedResource(&heap,
            D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(&resource)), "FSR continuity texture");
        return resource;
    };
    auto color = texture(kFormat), depth = texture(DXGI_FORMAT_R32_FLOAT),
         motion = texture(DXGI_FORMAT_R32G32_FLOAT);
    xrfg::D3D12FsrFrameGenerator generator;
    require_hresult(generator.initialize(fixture.device(), color->GetDesc(), kFormat),
                    "FSR continuity initialize");
    xrfg::D3D12FsrEyeInput input{};
    input.color = color.Get(); input.depth = depth.Get(); input.motion_vectors = motion.Get();
    input.color_rect = input.depth_rect = input.motion_rect = {0, 0, 64, 64};
    input.camera_pose.orientation.w = 1;
    input.guide_stream = 81; input.guide_epoch = 1;
    const auto step = [&](std::uint64_t serial, std::uint64_t previous, bool reset) {
        input.guide_serial = serial; input.guide_previous_serial = previous;
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
            ID3D12Resource* output{};
            require_hresult(generator.dispatch(list, {&input, 1}, &output),
                            "actual FSR continuity dispatch");
            require(output != nullptr, "FSR continuity output");
            require(generator.output_is_current(0) == reset,
                    "FSR must reset exactly at a temporal discontinuity");
        });
    };
    step(10, 9, true); step(11, 10, false);
    step(15, 14, true); step(16, 15, false);
    input.guide_stream = 82; step(17, 16, true); step(18, 17, false);
    ++input.guide_epoch; step(19, 18, true); step(20, 19, false);
    input.reset = true; step(21, 20, true);
    input.reset = false; step(22, 21, false);
    // Older unstamped clients retain their previous contract.
    input.guide_stream = 0; step(0, 0, false);
    std::cout << "Actual FSR provider: continuous, skipped, stream, epoch and explicit resets PASS\n";
}

void clear_double_wide_pattern(
    D3D12WarpFixture& fixture,
    ID3D12Resource* texture,
    UINT half_width,
    UINT height) {
    D3D12_DESCRIPTOR_HEAP_DESC heap_description{};
    heap_description.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heap_description.NumDescriptors = 1;
    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    require_hresult(
        fixture.device()->CreateDescriptorHeap(
            &heap_description,
            IID_PPV_ARGS(rtv_heap.GetAddressOf())),
        "ID3D12Device::CreateDescriptorHeap(double-wide RTV)");

    D3D12_RENDER_TARGET_VIEW_DESC rtv_description{};
    rtv_description.Format = kFormat;
    rtv_description.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
    rtv_description.Texture2DArray.MipSlice = 0;
    rtv_description.Texture2DArray.FirstArraySlice = 0;
    rtv_description.Texture2DArray.ArraySize = 1;
    fixture.device()->CreateRenderTargetView(
        texture,
        &rtv_description,
        rtv_heap->GetCPUDescriptorHandleForHeapStart());

    fixture.execute_and_wait([&](ID3D12GraphicsCommandList* command_list) {
        constexpr FLOAT kLeftColor[4] = {1.0F, 0.0F, 0.0F, 1.0F};
        constexpr FLOAT kRightColor[4] = {0.0F, 0.0F, 1.0F, 1.0F};
        const D3D12_RECT left_rect{
            0, 0, static_cast<LONG>(half_width), static_cast<LONG>(height)};
        const D3D12_RECT right_rect{
            static_cast<LONG>(half_width),
            0,
            static_cast<LONG>(half_width * 2U),
            static_cast<LONG>(height)};
        const D3D12_CPU_DESCRIPTOR_HANDLE rtv =
            rtv_heap->GetCPUDescriptorHandleForHeapStart();
        command_list->ClearRenderTargetView(rtv, kLeftColor, 1, &left_rect);
        command_list->ClearRenderTargetView(rtv, kRightColor, 1, &right_rect);
    });
}

[[nodiscard]] std::vector<std::uint8_t> readback_single_slice(
    D3D12WarpFixture& fixture,
    ID3D12Resource* texture,
    D3D12_RESOURCE_STATES initial_state,ID3D12CommandQueue* override_queue=nullptr) {
    const D3D12_RESOURCE_DESC description = texture->GetDesc();
    require(
        description.DepthOrArraySize == 1 &&
            description.Width <= std::numeric_limits<UINT>::max(),
        "single-slice readback texture shape is unsupported");
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    UINT row_count = 0;
    UINT64 row_size = 0;
    UINT64 total_size = 0;
    fixture.device()->GetCopyableFootprints(
        &description,
        0,
        1,
        0,
        &layout,
        &row_count,
        &row_size,
        &total_size);
    require(total_size != 0, "single-slice readback layout is empty");
    ComPtr<ID3D12Resource> readback = create_buffer(
        fixture,
        D3D12_HEAP_TYPE_READBACK,
        total_size,
        D3D12_RESOURCE_STATE_COPY_DEST);
    fixture.execute_and_wait([&](ID3D12GraphicsCommandList* command_list) {
        const D3D12_RESOURCE_BARRIER to_copy = transition_barrier(
            texture, initial_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
        command_list->ResourceBarrier(1, &to_copy);
        D3D12_TEXTURE_COPY_LOCATION source{};
        source.pResource = texture;
        source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION destination{};
        destination.pResource = readback.Get();
        destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        destination.PlacedFootprint = layout;
        command_list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        const D3D12_RESOURCE_BARRIER restore = transition_barrier(
            texture, D3D12_RESOURCE_STATE_COPY_SOURCE, initial_state);
        command_list->ResourceBarrier(1, &restore);
    },false,override_queue);

    const UINT width = static_cast<UINT>(description.Width);
    const UINT height = description.Height;
    require(
        row_count == height && row_size == width * kBytesPerPixel,
        "single-slice readback layout is unexpected");
    std::vector<std::uint8_t> output(
        static_cast<std::size_t>(width) * height * kBytesPerPixel);
    void* mapped = nullptr;
    const D3D12_RANGE read_range{0, static_cast<SIZE_T>(total_size)};
    require_hresult(
        readback->Map(0, &read_range, &mapped),
        "ID3D12Resource::Map(single-slice readback)");
    const auto* bytes = static_cast<const std::byte*>(mapped);
    for (UINT y = 0; y < height; ++y) {
        std::memcpy(
            output.data() + static_cast<std::size_t>(y) * width * kBytesPerPixel,
            bytes + layout.Offset +
                static_cast<std::size_t>(y) * layout.Footprint.RowPitch,
            static_cast<std::size_t>(row_size));
    }
    const D3D12_RANGE no_write{0, 0};
    readback->Unmap(0, &no_write);
    return output;
}

// Two real UEVR releases can be recorded before the first reconstruction executes.
// The first record must keep its own source eye, input depth and output guides.
void test_uevr_osr_inflight(D3D12WarpFixture& fixture) {
    constexpr UINT extent = 32;
    constexpr auto state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    const auto texture = [&](DXGI_FORMAT format, const std::array<float, 4>& color) {
        auto desc = stereo_texture_description(extent, extent);
        desc.DepthOrArraySize = 1;
        desc.Format = format;
        const auto props = heap_properties(D3D12_HEAP_TYPE_DEFAULT);
        ComPtr<ID3D12Resource> resource;
        require_hresult(fixture.device()->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE,
            &desc, state, nullptr, IID_PPV_ARGS(&resource)), "OSR input texture");
        D3D12_DESCRIPTOR_HEAP_DESC heap_desc{};
        heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heap_desc.NumDescriptors = 1;
        ComPtr<ID3D12DescriptorHeap> heap;
        require_hresult(fixture.device()->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap)), "OSR input RTV");
        const auto rtv = heap->GetCPUDescriptorHandleForHeapStart();
        fixture.device()->CreateRenderTargetView(resource.Get(), nullptr, rtv);
        fixture.execute_and_wait([&](auto* list) { list->ClearRenderTargetView(rtv, color.data(), 0, nullptr); });
        return resource;
    };
    auto red = texture(kFormat, {1, 0, 0, 1}), green = texture(kFormat, {0, 1, 0, 1});
    auto old_blue = texture(kFormat, {0, 0, 1, 1});
    std::array<ComPtr<ID3D12Resource>, 2> same, peer;
    std::array<xrfg::DlssMotionVectorFrame, 2> guides{};
    std::array<xrfg::UevrOsrFrame, 2> frames{};
    auto motion = texture(DXGI_FORMAT_R16G16_FLOAT, {});
    for (UINT eye = 0; eye < 2; ++eye) {
        same[eye] = create_single_slice_texture(fixture, extent, extent);
        peer[eye] = create_single_slice_texture(fixture, extent, extent);
        auto& guide = guides[eye];
        guide.depth = texture(DXGI_FORMAT_R32_FLOAT, {eye ? .25F : .125F, 0, 0, 0});
        guide.motion_vectors = motion;
        guide.stream = eye + 1; guide.epoch = 1;
        guide.publication = eye + 2;
        guide.depth_width = guide.depth_height = guide.motion_width = guide.motion_height = extent;
        guide.depth_resource_state = guide.resource_state = state;
        guide.depth_inverted = true;
        auto& frame = frames[eye];
        frame.source_eye = eye; frame.guide = &guide; frame.mode = 1;
        frame.relocate_same = frame.cameras_valid = true;
        frame.source_view_to_world = frame.same_view_to_world = frame.destination_view_to_world = xrfg::uevr_identity();
        frame.source_view_to_clip = frame.destination_view_to_clip = xrfg::uevr_projection_tangents(-1, 1, 1, -1, .1F);
    }
    xrfg::UevrOsrRenderer renderer;
    const auto capture = [&](UINT eye, ID3D12Resource* resource) {
        return renderer.capture_source(fixture.device(), fixture.queue(), resource, state, eye, &frames[eye].source);
    };
    const auto render = [&](UINT eye) {
        return renderer.render(fixture.device(), fixture.queue(), frames[eye], peer[eye].Get(), state, same[eye].Get(), state);
    };
    // Seed the opposite eye exactly as it existed BEFORE its next native copy.
    require_hresult(capture(1, old_blue.Get()), "previous opposite eye");
    require_hresult(render(1).result, "serial control");
    const auto pixel = [](const std::vector<std::uint8_t>& image) {
        RgbaBytes center{};
        std::memcpy(center.data(), image.data() + (extent * (extent / 2) + extent / 2) * 4, 4);
        return center;
    };
    require(pixel(readback_single_slice(fixture, same[1].Get(), state)) == RgbaBytes{0, 0, 255, 255},
        "serial control lost the original opposite eye");
    require_hresult(capture(0, red.Get()), "first real eye");
    fixture.execute_and_wait([](auto*) {});
    ComPtr<ID3D12Fence> gate;
    require_hresult(fixture.device()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&gate)), "queue gate");
    require_hresult(fixture.queue()->Wait(gate.Get(), 1), "hold both command lists");
    const auto first = render(0);
    const auto second_capture = capture(1, green.Get());
    const auto second = render(1);
    require_hresult(gate->Signal(1), "run both recorded frames");
    require_hresult(first.result, "first held render");
    require_hresult(second_capture, "second held capture");
    require_hresult(second.result, "second held render");
    for (UINT eye = 0; eye < 2; ++eye) {
        const auto expected = eye ? RgbaBytes{0, 255, 0, 255} : RgbaBytes{255, 0, 0, 255};
        const auto color = pixel(readback_single_slice(fixture, same[eye].Get(), state));
        std::cout << "held source " << eye << " relocated RGB " << +color[0] << ',' << +color[1] << ',' << +color[2] << '\n';
        require(color == expected, "relocated eye read another publication's colour");
        require(pixel(readback_single_slice(fixture, peer[eye].Get(), state)) == expected,
            "stereo-only missing eye read another publication's colour");
        const auto& result = eye ? second : first;
        for (const auto& set : result.guides) {
            require(set && set->eyes[0], "missing shown-eye guide");
            const auto bytes = pixel(readback_single_slice(fixture, set->eyes[0]->depth.Get(),
                set->eyes[0]->depth_resource_state));
            float depth{};
            std::memcpy(&depth, bytes.data(), sizeof(depth));
            require(std::abs(depth - (eye ? .25F : .125F)) < 1e-5F,
                "depth extraction or shown guide read another publication's bindings");
        }
    }
    // The F8 native reference must be the last successful reconstruction's
    // input, even if a newer application release has already reused its eye.
    require(!renderer.previous_native_peer(0, 3).image && !renderer.previous_native_peer(1, 4).image,
        "diagnostics returned a different eye or an unmatched native publication");
    require_hresult(capture(0, green.Get()), "recapture without reconstructing the eye");
    const auto previous = renderer.previous_native_peer(1, 3);
    require(previous.image && previous.stream == guides[0].stream && previous.publication == 2,
        "missing exact previous native identity");
    require(pixel(readback_single_slice(fixture, previous.image, D3D12_RESOURCE_STATE_COMMON)) == RgbaBytes{255, 0, 0, 255},
        "historical native reference followed a reused incoming eye texture");
    // A cross-queue producer can recycle its pool independently. A protected
    // snapshot must remain pinned through this command-list slot's fence.
    D3D12_COMMAND_QUEUE_DESC queue_desc{};
    queue_desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> producer;
    require_hresult(fixture.device()->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&producer)), "independent producer");
    auto& guide = guides[0];
    guide.producer_queue = producer;
    const auto unprotected = render(0);
    require(FAILED(unprotected.result) && unprotected.reason == 21, "unprotected cross-queue snapshot accepted");
    guide.motion_retention = std::make_shared<xrfg::DlssSnapshotRetention>();
    guide.depth_retention = std::make_shared<xrfg::DlssSnapshotRetention>();
    std::weak_ptr<xrfg::DlssSnapshotRetention> lifetime = guide.depth_retention;
    require_hresult(fixture.queue()->Wait(gate.Get(), 2), "hold cross-queue snapshot");
    const auto pinned = render(0);
    guide.motion_retention.reset();
    guide.depth_retention.reset();
    const bool retained_while_queued = !lifetime.expired();
    require_hresult(gate->Signal(2), "release cross-queue snapshot");
    require_hresult(pinned.result, "protected cross-queue snapshot refused");
    require(retained_while_queued, "native depth pool lost its consumer before the GPU read");
    // All three allocator slots have now retired. Reuse each once.
    fixture.execute_and_wait([](auto*) {});
    for (unsigned i = 0; i < 3; ++i) require_hresult(capture(1, green.Get()), "recycle recording slot");
    require(lifetime.expired(), "retired consumer still pins the native guide pool");
    renderer.reset_history();
    require(!renderer.previous_native_peer(1, 3).image, "diagnostics reused native colour across a source reset");

    // The follow decision is made by the game-thread camera policy. The renderer
    // can use the current vectors only if their previous native source is still
    // this eye's N-2 history and the other eye supplied the intervening frame.
    for (unsigned eye = 0; eye < 2; ++eye) {
        frames[eye].mode = 3;
        frames[eye].history_motion = true;
        guides[eye].producer_queue.Reset();
        guides[eye].stream = eye ? 23 : 17;
        guides[eye].epoch = eye ? 5 : 3;
    }
    const auto check_followed = [&](unsigned eye, std::uint64_t publication, std::uint64_t serial,
        std::uint64_t previous_serial, bool moving, bool expected_bound, const char* message) {
        auto& native = guides[eye];
        native.publication = publication;
        native.serial = serial;
        native.previous_serial = previous_serial;
        frames[eye].followed_vertical_step = moving;
        require_hresult(capture(eye, eye ? green.Get() : red.Get()), "capture native followed-motion source");
        const auto result = render(eye);
        require_hresult(result.result, "render native followed-motion source");
        require(result.followed_motion_bound == expected_bound, message);
    };
    check_followed(0, 100, 70,  69, true,  false, "cold left eye bound current motion");
    check_followed(1, 101, 190, 189, true,  false, "first right eye borrowed the left eye's native history");
    check_followed(0, 102, 71,  70, true,  true,  "left eye failed to bind its exact N-2 native history");
    check_followed(1, 103, 191, 190, true,  true,  "right eye failed to bind its own stream and epoch");
    check_followed(0, 104, 72,  71, false, false, "stationary pawn enabled followed motion");
    check_followed(1, 105, 192,  71, true,  false, "previous serial from another eye enabled followed motion");
    check_followed(0, 106, 73,  72, true,  true,  "stationary frame prevented the next valid jump");
    check_followed(1, 107, 193, 192, true,  true,  "new native receipt failed to recover the right eye");
    ++guides[0].epoch;
    check_followed(0, 108, 74,  73, true,  false, "producer epoch change retained old motion");
    check_followed(1, 110, 194, 193, true,  false, "missing N-1 peer publication enabled followed motion");
    check_followed(0, 111, 75,  74, true,  false, "missing N-2 source publication enabled followed motion");
    check_followed(1, 112, 195, 194, true,  true,  "consecutive native frames did not recover after the gap");
    guides[0].scale_y = 0;
    check_followed(0, 113, 76, 75, true, false, "zero vertical motion scale classified a static surface");
    guides[1].jittered = true;
    check_followed(1, 114, 196, 195, true, false, "jittered vectors enabled followed motion");

    // One extra native image per full capture, independent of eye count.
    auto& recorder = xrfg::manager();
    require(!xrfg::two_frame_capture_claim_uevr_history(), "idle capture claimed native history");
    for (unsigned session = 0; session < 2; ++session) {
        recorder.session = std::make_shared<xrfg::Session>();
        recorder.active_frame = 1;
        require(xrfg::two_frame_capture_claim_uevr_history(), "first native reference rejected");
        recorder.active_frame = 2;
        require(!xrfg::two_frame_capture_claim_uevr_history(), "duplicate native reference accepted");
        recorder.active_frame = 0;
        recorder.session.reset();
    }


}

[[nodiscard]] ComPtr<ID3D12Resource> create_depth_source_texture(
    D3D12WarpFixture& fixture,
    D3D12_RESOURCE_FLAGS additional_flags = D3D12_RESOURCE_FLAG_NONE) {
    D3D12_RESOURCE_DESC description = stereo_texture_description();
    description.Format = kDepthFormat;
    description.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
        D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | additional_flags);

    D3D12_CLEAR_VALUE clear_value{};
    clear_value.Format = kDepthFormat;
    clear_value.DepthStencil.Depth = 1.0F;
    clear_value.DepthStencil.Stencil = 0;

    const D3D12_HEAP_PROPERTIES properties = heap_properties(D3D12_HEAP_TYPE_DEFAULT);
    ComPtr<ID3D12Resource> texture;
    require_hresult(
        fixture.device()->CreateCommittedResource(
            &properties,
            D3D12_HEAP_FLAG_NONE,
            &description,
            D3D12_RESOURCE_STATE_DEPTH_WRITE,
            &clear_value,
            IID_PPV_ARGS(texture.GetAddressOf())),
        "ID3D12Device::CreateCommittedResource(depth source texture)");
    return texture;
}

[[nodiscard]] ComPtr<ID3D12Resource> create_buffer(
    D3D12WarpFixture& fixture,
    D3D12_HEAP_TYPE heap_type,
    std::uint64_t size,
    D3D12_RESOURCE_STATES initial_state) {
    D3D12_RESOURCE_DESC description{};
    description.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    description.Alignment = 0;
    description.Width = size;
    description.Height = 1;
    description.DepthOrArraySize = 1;
    description.MipLevels = 1;
    description.Format = DXGI_FORMAT_UNKNOWN;
    description.SampleDesc.Count = 1;
    description.SampleDesc.Quality = 0;
    description.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    description.Flags = D3D12_RESOURCE_FLAG_NONE;

    const D3D12_HEAP_PROPERTIES properties = heap_properties(heap_type);
    ComPtr<ID3D12Resource> buffer;
    require_hresult(
        fixture.device()->CreateCommittedResource(
            &properties,
            D3D12_HEAP_FLAG_NONE,
            &description,
            initial_state,
            nullptr,
            IID_PPV_ARGS(buffer.GetAddressOf())),
        "ID3D12Device::CreateCommittedResource(buffer)");
    return buffer;
}

[[nodiscard]] StereoPattern make_pattern(std::uint8_t seed) {
    StereoPattern pattern;
    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        auto& bytes = pattern[eye];
        bytes.resize(static_cast<std::size_t>(kWidth) * kHeight * kBytesPerPixel);
        for (UINT y = 0; y < kHeight; ++y) {
            for (UINT x = 0; x < kWidth; ++x) {
                const std::size_t offset =
                    (static_cast<std::size_t>(y) * kWidth + x) * kBytesPerPixel;
                bytes[offset + 0] = static_cast<std::uint8_t>(seed + eye * 37U + x * 11U + y * 3U);
                bytes[offset + 1] = static_cast<std::uint8_t>(seed + eye * 19U + x * 5U + y * 17U);
                bytes[offset + 2] = static_cast<std::uint8_t>(seed + eye * 53U + x * 7U + y * 13U);
                bytes[offset + 3] = static_cast<std::uint8_t>(255U - eye * 7U - x - y);
            }
        }
    }
    return pattern;
}

[[nodiscard]] ReprojectionViews make_reprojection_views(float yaw_radians = 0.0F) {
    ReprojectionViews views{};
    const float half_yaw = yaw_radians * 0.5F;
    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        views[eye].pose.orientation.y = std::sin(half_yaw);
        views[eye].pose.orientation.w = std::cos(half_yaw);
        views[eye].pose.position.x = eye == 0 ? -0.032F : 0.032F;
        views[eye].fov.angle_left = eye == 0 ? -0.7853981633974483F
                                             : -0.7504915783575616F;
        views[eye].fov.angle_right = eye == 0 ? 0.7504915783575616F
                                              : 0.7853981633974483F;
        views[eye].fov.angle_up = eye == 0 ? 0.6108652381980153F
                                           : 0.5934119456780721F;
        views[eye].fov.angle_down = eye == 0 ? -0.5934119456780721F
                                             : -0.6108652381980153F;
    }
    return views;
}

[[nodiscard]] StereoPattern make_solid_pattern(
    const std::array<RgbaBytes, kEyeCount>& colors) {
    StereoPattern pattern;
    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        auto& bytes = pattern[eye];
        bytes.resize(static_cast<std::size_t>(kWidth) * kHeight * kBytesPerPixel);
        for (std::size_t offset = 0; offset < bytes.size(); offset += kBytesPerPixel) {
            std::copy(colors[eye].begin(), colors[eye].end(), bytes.begin() + offset);
        }
    }
    return pattern;
}

[[nodiscard]] StereoPattern midpoint_pattern(
    const StereoPattern& previous,
    const StereoPattern& current) {
    StereoPattern midpoint;
    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        require(
            previous[eye].size() == current[eye].size(),
            "cannot compute a midpoint for differently sized stereo patterns");
        midpoint[eye].resize(previous[eye].size());
        for (std::size_t index = 0; index < previous[eye].size(); ++index) {
            midpoint[eye][index] = static_cast<std::uint8_t>(
                (static_cast<std::uint16_t>(previous[eye][index]) +
                 static_cast<std::uint16_t>(current[eye][index])) /
                2U);
        }
    }
    return midpoint;
}

[[nodiscard]] RgbaBytes motion_texel(UINT x, UINT y, UINT eye) noexcept {
    const float xf = static_cast<float>(x);
    const float yf = static_cast<float>(y);
    const float eye_phase = static_cast<float>(eye) * 0.7F;
    const auto channel = [](float value) noexcept {
        return static_cast<std::uint8_t>(std::lround(
            std::clamp(value, 0.0F, 255.0F)));
    };
    return {
        channel(128.0F + 82.0F * std::sin(xf * 0.061F + eye_phase) +
                31.0F * std::cos(yf * 0.093F)),
        channel(126.0F + 76.0F * std::sin((xf + yf) * 0.047F + eye_phase) +
                34.0F * std::cos((xf - yf) * 0.037F)),
        channel(124.0F + 69.0F * std::cos(xf * 0.041F - eye_phase) +
                41.0F * std::sin(yf * 0.071F)),
        255,
    };
}

[[nodiscard]] StereoPattern translated_motion_pattern(
    UINT width,
    UINT height,
    const std::array<int, kEyeCount>& translations) {
    StereoPattern pattern;
    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        auto& bytes = pattern[eye];
        bytes.resize(
            static_cast<std::size_t>(width) * height * kBytesPerPixel,
            0);
        for (std::size_t offset = 3; offset < bytes.size(); offset += kBytesPerPixel) {
            bytes[offset] = 255;
        }
        for (UINT y = 0; y < height; ++y) {
            for (UINT x = 0; x < width; ++x) {
                const int target_x = static_cast<int>(x) + translations[eye];
                if (target_x < 0 || target_x >= static_cast<int>(width)) {
                    continue;
                }
                const RgbaBytes texel = motion_texel(x, y, eye);
                const std::size_t destination =
                    (static_cast<std::size_t>(y) * width +
                     static_cast<std::size_t>(target_x)) *
                    kBytesPerPixel;
                std::copy(texel.begin(), texel.end(), bytes.begin() + destination);
            }
        }
    }
    return pattern;
}

[[nodiscard]] xrfg::Vec3 cross_product(
    const xrfg::Vec3& left,
    const xrfg::Vec3& right) noexcept {
    return {
        left.y * right.z - left.z * right.y,
        left.z * right.x - left.x * right.z,
        left.x * right.y - left.y * right.x,
    };
}

[[nodiscard]] xrfg::Vec3 rotate_vector(
    const xrfg::Quaternion& quaternion,
    const xrfg::Vec3& input) noexcept {
    const xrfg::Vec3 axis{quaternion.x, quaternion.y, quaternion.z};
    const xrfg::Vec3 inner = cross_product(axis, input);
    const xrfg::Vec3 adjusted{
        inner.x + quaternion.w * input.x,
        inner.y + quaternion.w * input.y,
        inner.z + quaternion.w * input.z,
    };
    const xrfg::Vec3 outer = cross_product(axis, adjusted);
    return {
        input.x + 2.0F * outer.x,
        input.y + 2.0F * outer.y,
        input.z + 2.0F * outer.z,
    };
}

[[nodiscard]] std::uint8_t direction_channel(float value) noexcept {
    return static_cast<std::uint8_t>(std::lround(std::clamp(value, 0.0F, 255.0F)));
}

[[nodiscard]] StereoPattern ray_direction_pattern(
    UINT width,
    UINT height,
    const ReprojectionViews& views) {
    StereoPattern pattern;
    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        auto& bytes = pattern[eye];
        bytes.resize(static_cast<std::size_t>(width) * height * kBytesPerPixel);
        const auto& view = views[eye];
        const float left = std::tan(view.fov.angle_left);
        const float right = std::tan(view.fov.angle_right);
        const float top = std::tan(view.fov.angle_up);
        const float bottom = std::tan(view.fov.angle_down);
        const xrfg::D3D12ImageRect rect =
            view.image_rect.width == 0 && view.image_rect.height == 0
                ? xrfg::D3D12ImageRect{0, 0, width, height}
                : view.image_rect;
        for (UINT y = 0; y < height; ++y) {
            for (UINT x = 0; x < width; ++x) {
                const std::size_t offset =
                    (static_cast<std::size_t>(y) * width + x) * kBytesPerPixel;
                if (x < rect.offset_x || y < rect.offset_y ||
                    x >= rect.offset_x + rect.width ||
                    y >= rect.offset_y + rect.height) {
                    bytes[offset + 0] = 0;
                    bytes[offset + 1] = 0;
                    bytes[offset + 2] = 0;
                    bytes[offset + 3] = 255;
                    continue;
                }
                const float u =
                    (static_cast<float>(x - rect.offset_x) + 0.5F) /
                    static_cast<float>(rect.width);
                const float v =
                    (static_cast<float>(y - rect.offset_y) + 0.5F) /
                    static_cast<float>(rect.height);
                const float tangent_x = left + (right - left) * u;
                const float tangent_y = top + (bottom - top) * v;
                const xrfg::Vec3 world_ray = rotate_vector(
                    view.pose.orientation,
                    {tangent_x, tangent_y, -1.0F});
                const float azimuth = std::atan2(world_ray.x, -world_ray.z);
                const float elevation = std::atan2(
                    world_ray.y,
                    std::sqrt(world_ray.x * world_ray.x +
                              world_ray.z * world_ray.z));
                const float red =
                    127.5F + 74.0F * std::sin(azimuth * 7.0F + elevation * 2.0F) +
                    31.0F * std::cos(azimuth * 3.0F - elevation * 5.0F);
                const float green =
                    127.5F + 69.0F * std::cos(azimuth * 5.0F + elevation * 4.0F) +
                    27.0F * std::sin(azimuth * 11.0F - elevation * 2.0F);
                const float blue =
                    127.5F + 71.0F * std::sin(azimuth * 9.0F - elevation * 3.0F) +
                    29.0F * std::cos(azimuth * 4.0F + elevation * 6.0F);
                bytes[offset + 0] = direction_channel(red);
                bytes[offset + 1] = direction_channel(green);
                bytes[offset + 2] = direction_channel(blue);
                bytes[offset + 3] = 255;
            }
        }
    }
    return pattern;
}

[[nodiscard]] bool target_pixel_maps_to_source(
    const xrfg::D3D12ReprojectionView& source,
    const xrfg::D3D12ReprojectionView& target,
    UINT width,
    UINT height,
    UINT x,
    UINT y, float* mapped_x=nullptr, float* mapped_y=nullptr) noexcept {
    const xrfg::D3D12ImageRect source_rect =
        source.image_rect.width == 0 && source.image_rect.height == 0
            ? xrfg::D3D12ImageRect{0, 0, width, height}
            : source.image_rect;
    const xrfg::D3D12ImageRect target_rect =
        target.image_rect.width == 0 && target.image_rect.height == 0
            ? xrfg::D3D12ImageRect{0, 0, width, height}
            : target.image_rect;
    if (x < target_rect.offset_x || y < target_rect.offset_y ||
        x >= target_rect.offset_x + target_rect.width ||
        y >= target_rect.offset_y + target_rect.height) {
        return false;
    }
    const float u =
        (static_cast<float>(x - target_rect.offset_x) + 0.5F) /
        static_cast<float>(target_rect.width);
    const float v =
        (static_cast<float>(y - target_rect.offset_y) + 0.5F) /
        static_cast<float>(target_rect.height);
    const float target_x = std::tan(target.fov.angle_left) +
                           (std::tan(target.fov.angle_right) -
                            std::tan(target.fov.angle_left)) *
                               u;
    const float target_y = std::tan(target.fov.angle_up) +
                           (std::tan(target.fov.angle_down) -
                            std::tan(target.fov.angle_up)) *
                               v;
    const xrfg::Vec3 world_ray = rotate_vector(
        target.pose.orientation,
        {target_x, target_y, -1.0F});
    const xrfg::Quaternion inverse_source{
        -source.pose.orientation.x,
        -source.pose.orientation.y,
        -source.pose.orientation.z,
        source.pose.orientation.w,
    };
    const xrfg::Vec3 source_ray = rotate_vector(inverse_source, world_ray);
    if (source_ray.z >= -1.0e-5F) {
        return false;
    }
    const float tangent_x = source_ray.x / -source_ray.z;
    const float tangent_y = source_ray.y / -source_ray.z;
    const float left = std::tan(source.fov.angle_left);
    const float right = std::tan(source.fov.angle_right);
    const float top = std::tan(source.fov.angle_up);
    const float bottom = std::tan(source.fov.angle_down);
    const float source_u = (tangent_x - left) / (right - left);
    const float source_v = (tangent_y - top) / (bottom - top);
    const float source_x = static_cast<float>(source_rect.offset_x) +
                           source_u * static_cast<float>(source_rect.width) -
                           0.5F;
    const float source_y = static_cast<float>(source_rect.offset_y) +
                           source_v * static_cast<float>(source_rect.height) -
                           0.5F;
    if (mapped_x) *mapped_x=source_x;
    if (mapped_y) *mapped_y=source_y;
    return source_x >= static_cast<float>(source_rect.offset_x) - 0.5F &&
           source_y >= static_cast<float>(source_rect.offset_y) - 0.5F &&
           source_x <= static_cast<float>(source_rect.offset_x + source_rect.width) - 0.5F &&
           source_y <= static_cast<float>(source_rect.offset_y + source_rect.height) - 0.5F;
}

[[nodiscard]] double mean_absolute_rgb_error_rect(
    const StereoPattern& actual,
    const StereoPattern& expected,
    UINT texture_width,
    UINT eye,
    const xrfg::D3D12ImageRect& rect,
    UINT margin) {
    require(
        eye < kEyeCount && margin * 2U < rect.width &&
            margin * 2U < rect.height &&
            actual[eye].size() == expected[eye].size(),
        "invalid viewport MAE input");
    double total = 0.0;
    std::size_t sample_count = 0;
    for (UINT y = rect.offset_y + margin;
         y + margin < rect.offset_y + rect.height;
         ++y) {
        for (UINT x = rect.offset_x + margin;
             x + margin < rect.offset_x + rect.width;
             ++x) {
            const std::size_t offset =
                (static_cast<std::size_t>(y) * texture_width + x) *
                kBytesPerPixel;
            for (UINT channel = 0; channel < 3; ++channel) {
                total += std::abs(
                    static_cast<int>(actual[eye][offset + channel]) -
                    static_cast<int>(expected[eye][offset + channel]));
                ++sample_count;
            }
        }
    }
    require(sample_count != 0, "viewport MAE has no samples");
    return total / static_cast<double>(sample_count);
}

[[nodiscard]] double mean_absolute_rgb_error(
    const StereoPattern& actual,
    const StereoPattern& expected,
    UINT width,
    UINT height,
    UINT eye,
    UINT margin) {
    require(
        eye < kEyeCount && margin * 2U < width && margin * 2U < height &&
            actual[eye].size() == expected[eye].size(),
        "invalid stereo MAE input");
    double total = 0.0;
    std::size_t sample_count = 0;
    for (UINT y = margin; y + margin < height; ++y) {
        for (UINT x = margin; x + margin < width; ++x) {
            const std::size_t offset =
                (static_cast<std::size_t>(y) * width + x) * kBytesPerPixel;
            for (UINT channel = 0; channel < 3; ++channel) {
                total += std::abs(
                    static_cast<int>(actual[eye][offset + channel]) -
                    static_cast<int>(expected[eye][offset + channel]));
                ++sample_count;
            }
        }
    }
    require(sample_count != 0, "stereo MAE has no samples");
    return total / static_cast<double>(sample_count);
}

void get_copy_layouts(
    ID3D12Device* device,
    const D3D12_RESOURCE_DESC& description,
    std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, kEyeCount>* layouts,
    std::array<UINT, kEyeCount>* row_counts,
    std::array<UINT64, kEyeCount>* row_sizes,
    UINT64* total_size) {
    require(description.DepthOrArraySize > 0 && description.DepthOrArraySize <= kEyeCount,
        "test texture array size is unsupported");
    device->GetCopyableFootprints(
        &description,
        0,
        description.DepthOrArraySize,
        0,
        layouts->data(),
        row_counts->data(),
        row_sizes->data(),
        total_size);
    require(*total_size > 0, "GetCopyableFootprints returned an empty layout");
}

void upload_pattern(
    D3D12WarpFixture& fixture,
    ID3D12Resource* texture,
    const StereoPattern& pattern) {
    require(texture != nullptr, "upload target is null");
    const D3D12_RESOURCE_DESC description = texture->GetDesc();
    std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, kEyeCount> layouts{};
    std::array<UINT, kEyeCount> row_counts{};
    std::array<UINT64, kEyeCount> row_sizes{};
    UINT64 total_size = 0;
    get_copy_layouts(
        fixture.device(),
        description,
        &layouts,
        &row_counts,
        &row_sizes,
        &total_size);

    ComPtr<ID3D12Resource> upload = create_buffer(
        fixture,
        D3D12_HEAP_TYPE_UPLOAD,
        total_size,
        D3D12_RESOURCE_STATE_GENERIC_READ);
    void* mapped_memory = nullptr;
    const D3D12_RANGE no_read{0, 0};
    require_hresult(upload->Map(0, &no_read, &mapped_memory), "ID3D12Resource::Map(upload)");
    auto* mapped_bytes = static_cast<std::byte*>(mapped_memory);
    const UINT width = static_cast<UINT>(description.Width);
    const UINT height = description.Height;
    for (UINT eye = 0; eye < description.DepthOrArraySize; ++eye) {
        require(row_counts[eye] == height, "unexpected upload row count");
        require(
            row_sizes[eye] == static_cast<UINT64>(width) * kBytesPerPixel,
            "unexpected upload row size");
        require(
            pattern[eye].size() ==
                static_cast<std::size_t>(width) * height * kBytesPerPixel,
            "upload pattern dimensions do not match the texture");
        for (UINT y = 0; y < height; ++y) {
            std::byte* destination =
                mapped_bytes + layouts[eye].Offset +
                static_cast<std::size_t>(y) * layouts[eye].Footprint.RowPitch;
            const std::uint8_t* source =
                pattern[eye].data() +
                static_cast<std::size_t>(y) * width * kBytesPerPixel;
            std::memcpy(destination, source, static_cast<std::size_t>(row_sizes[eye]));
        }
    }
    upload->Unmap(0, nullptr);

    fixture.execute_and_wait([&](ID3D12GraphicsCommandList* command_list) {
        const D3D12_RESOURCE_BARRIER to_copy_destination = transition_barrier(
            texture,
            D3D12_RESOURCE_STATE_RENDER_TARGET,
            D3D12_RESOURCE_STATE_COPY_DEST);
        command_list->ResourceBarrier(1, &to_copy_destination);
        for (UINT eye = 0; eye < description.DepthOrArraySize; ++eye) {
            D3D12_TEXTURE_COPY_LOCATION source{};
            source.pResource = upload.Get();
            source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            source.PlacedFootprint = layouts[eye];

            D3D12_TEXTURE_COPY_LOCATION destination{};
            destination.pResource = texture;
            destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            destination.SubresourceIndex = eye;
            command_list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        }
        const D3D12_RESOURCE_BARRIER to_render_target = transition_barrier(
            texture,
            D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_RENDER_TARGET);
        command_list->ResourceBarrier(1, &to_render_target);
    });
}

template <typename MotionForPixel>
[[nodiscard]] ComPtr<ID3D12Resource> create_and_upload_game_motion_field(
    D3D12WarpFixture& fixture,
    UINT width,
    UINT height,
    MotionForPixel&& motion_for_pixel) {
    D3D12_RESOURCE_DESC description = stereo_texture_description(width, height);
    description.Format = DXGI_FORMAT_R32G32_FLOAT;
    description.Flags = D3D12_RESOURCE_FLAG_NONE;
    const D3D12_HEAP_PROPERTIES properties =
        heap_properties(D3D12_HEAP_TYPE_DEFAULT);
    ComPtr<ID3D12Resource> texture;
    require_hresult(
        fixture.device()->CreateCommittedResource(
            &properties,
            D3D12_HEAP_FLAG_NONE,
            &description,
            D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr,
            IID_PPV_ARGS(texture.GetAddressOf())),
        "ID3D12Device::CreateCommittedResource(game motion)");

    std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, kEyeCount> layouts{};
    std::array<UINT, kEyeCount> row_counts{};
    std::array<UINT64, kEyeCount> row_sizes{};
    UINT64 total_size = 0;
    get_copy_layouts(
        fixture.device(),
        description,
        &layouts,
        &row_counts,
        &row_sizes,
        &total_size);
    ComPtr<ID3D12Resource> upload = create_buffer(
        fixture,
        D3D12_HEAP_TYPE_UPLOAD,
        total_size,
        D3D12_RESOURCE_STATE_GENERIC_READ);
    void* mapped_memory = nullptr;
    const D3D12_RANGE no_read{0, 0};
    require_hresult(
        upload->Map(0, &no_read, &mapped_memory),
        "ID3D12Resource::Map(game motion upload)");
    auto* mapped_bytes = static_cast<std::byte*>(mapped_memory);
    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        require(row_counts[eye] == height, "unexpected game-motion row count");
        require(
            row_sizes[eye] == static_cast<UINT64>(width) * sizeof(float) * 2U,
            "unexpected game-motion row size");
        for (UINT y = 0; y < height; ++y) {
            auto* row = reinterpret_cast<float*>(
                mapped_bytes + layouts[eye].Offset +
                static_cast<std::size_t>(y) * layouts[eye].Footprint.RowPitch);
            for (UINT x = 0; x < width; ++x) {
                const auto motion = motion_for_pixel(eye, x, y);
                row[x * 2U] = motion[0];
                row[x * 2U + 1U] = motion[1];
            }
        }
    }
    upload->Unmap(0, nullptr);
    fixture.execute_and_wait([&](ID3D12GraphicsCommandList* command_list) {
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            D3D12_TEXTURE_COPY_LOCATION source{};
            source.pResource = upload.Get();
            source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            source.PlacedFootprint = layouts[eye];
            D3D12_TEXTURE_COPY_LOCATION destination{};
            destination.pResource = texture.Get();
            destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            destination.SubresourceIndex = eye;
            command_list->CopyTextureRegion(
                &destination, 0, 0, 0, &source, nullptr);
        }
        const D3D12_RESOURCE_BARRIER ready = transition_barrier(
            texture.Get(),
            D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        command_list->ResourceBarrier(1, &ready);
    });
    return texture;
}

[[nodiscard]] ComPtr<ID3D12Resource> create_and_upload_game_motion(
    D3D12WarpFixture& fixture,
    UINT width,
    UINT height,
    const std::array<float, kEyeCount>& horizontal_motion) {
    D3D12_RESOURCE_DESC description = stereo_texture_description(width, height);
    description.Format = DXGI_FORMAT_R32G32_FLOAT;
    description.Flags = D3D12_RESOURCE_FLAG_NONE;
    const D3D12_HEAP_PROPERTIES properties =
        heap_properties(D3D12_HEAP_TYPE_DEFAULT);
    ComPtr<ID3D12Resource> texture;
    require_hresult(
        fixture.device()->CreateCommittedResource(
            &properties,
            D3D12_HEAP_FLAG_NONE,
            &description,
            D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr,
            IID_PPV_ARGS(texture.GetAddressOf())),
        "ID3D12Device::CreateCommittedResource(game motion)");

    std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, kEyeCount> layouts{};
    std::array<UINT, kEyeCount> row_counts{};
    std::array<UINT64, kEyeCount> row_sizes{};
    UINT64 total_size = 0;
    get_copy_layouts(
        fixture.device(),
        description,
        &layouts,
        &row_counts,
        &row_sizes,
        &total_size);
    ComPtr<ID3D12Resource> upload = create_buffer(
        fixture,
        D3D12_HEAP_TYPE_UPLOAD,
        total_size,
        D3D12_RESOURCE_STATE_GENERIC_READ);
    void* mapped_memory = nullptr;
    const D3D12_RANGE no_read{0, 0};
    require_hresult(
        upload->Map(0, &no_read, &mapped_memory),
        "ID3D12Resource::Map(game motion upload)");
    auto* mapped_bytes = static_cast<std::byte*>(mapped_memory);
    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        require(row_counts[eye] == height, "unexpected game-motion row count");
        require(
            row_sizes[eye] == static_cast<UINT64>(width) * sizeof(float) * 2U,
            "unexpected game-motion row size");
        for (UINT y = 0; y < height; ++y) {
            auto* row = reinterpret_cast<float*>(
                mapped_bytes + layouts[eye].Offset +
                static_cast<std::size_t>(y) * layouts[eye].Footprint.RowPitch);
            for (UINT x = 0; x < width; ++x) {
                row[x * 2U] = horizontal_motion[eye];
                row[x * 2U + 1U] = 0.0F;
            }
        }
    }
    upload->Unmap(0, nullptr);
    fixture.execute_and_wait([&](ID3D12GraphicsCommandList* command_list) {
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            D3D12_TEXTURE_COPY_LOCATION source{};
            source.pResource = upload.Get();
            source.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            source.PlacedFootprint = layouts[eye];
            D3D12_TEXTURE_COPY_LOCATION destination{};
            destination.pResource = texture.Get();
            destination.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            destination.SubresourceIndex = eye;
            command_list->CopyTextureRegion(
                &destination, 0, 0, 0, &source, nullptr);
        }
        const D3D12_RESOURCE_BARRIER ready = transition_barrier(
            texture.Get(),
            D3D12_RESOURCE_STATE_COPY_DEST,
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        command_list->ResourceBarrier(1, &ready);
    });
    return texture;
}

[[nodiscard]] StereoPattern readback_pattern(
    D3D12WarpFixture& fixture,
    ID3D12Resource* texture,
    D3D12_RESOURCE_STATES initial_state,ID3D12CommandQueue* copy_queue=nullptr) {
    require(texture != nullptr, "readback source is null");
    const D3D12_RESOURCE_DESC description = texture->GetDesc();
    require(
        description.Width <= std::numeric_limits<UINT>::max() &&
            description.DepthOrArraySize == kEyeCount,
        "readback texture shape is unsupported");
    const UINT width = static_cast<UINT>(description.Width);
    const UINT height = description.Height;
    std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, kEyeCount> layouts{};
    std::array<UINT, kEyeCount> row_counts{};
    std::array<UINT64, kEyeCount> row_sizes{};
    UINT64 total_size = 0;
    get_copy_layouts(
        fixture.device(),
        description,
        &layouts,
        &row_counts,
        &row_sizes,
        &total_size);

    ComPtr<ID3D12Resource> readback = create_buffer(
        fixture,
        D3D12_HEAP_TYPE_READBACK,
        total_size,
        D3D12_RESOURCE_STATE_COPY_DEST);
    fixture.execute_and_wait([&](ID3D12GraphicsCommandList* command_list) {
        const D3D12_RESOURCE_BARRIER to_copy_source = transition_barrier(
            texture,
            initial_state,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
        command_list->ResourceBarrier(1, &to_copy_source);
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            D3D12_TEXTURE_COPY_LOCATION source{};
            source.pResource = texture;
            source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            source.SubresourceIndex = eye;

            D3D12_TEXTURE_COPY_LOCATION destination{};
            destination.pResource = readback.Get();
            destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            destination.PlacedFootprint = layouts[eye];
            command_list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        }
        const D3D12_RESOURCE_BARRIER restore_state = transition_barrier(
            texture,
            D3D12_RESOURCE_STATE_COPY_SOURCE,
            initial_state);
        command_list->ResourceBarrier(1, &restore_state);
    },copy_queue==nullptr,copy_queue);

    StereoPattern result;
    void* mapped_memory = nullptr;
    const D3D12_RANGE read_range{0, static_cast<SIZE_T>(total_size)};
    require_hresult(
        readback->Map(0, &read_range, &mapped_memory),
        "ID3D12Resource::Map(pattern readback)");
    const auto* mapped_bytes = static_cast<const std::byte*>(mapped_memory);
    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        require(
            row_counts[eye] == height &&
                row_sizes[eye] == static_cast<UINT64>(width) * kBytesPerPixel,
            "unexpected pattern readback layout");
        result[eye].resize(
            static_cast<std::size_t>(width) * height * kBytesPerPixel);
        for (UINT y = 0; y < height; ++y) {
            const std::byte* source =
                mapped_bytes + layouts[eye].Offset +
                static_cast<std::size_t>(y) * layouts[eye].Footprint.RowPitch;
            std::uint8_t* destination =
                result[eye].data() +
                static_cast<std::size_t>(y) * width * kBytesPerPixel;
            std::memcpy(destination, source, static_cast<std::size_t>(row_sizes[eye]));
        }
    }
    const D3D12_RANGE no_write{0, 0};
    readback->Unmap(0, &no_write);
    return result;
}

void require_readback_matches(
    D3D12WarpFixture& fixture,
    ID3D12Resource* texture,
    const StereoPattern& expected,
    const char* label,
    D3D12_RESOURCE_STATES initial_state = D3D12_RESOURCE_STATE_COMMON) {
    require(texture != nullptr, std::string(label) + " resource is null");
    const D3D12_RESOURCE_DESC description = texture->GetDesc();
    std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, kEyeCount> layouts{};
    std::array<UINT, kEyeCount> row_counts{};
    std::array<UINT64, kEyeCount> row_sizes{};
    UINT64 total_size = 0;
    get_copy_layouts(
        fixture.device(),
        description,
        &layouts,
        &row_counts,
        &row_sizes,
        &total_size);

    ComPtr<ID3D12Resource> readback = create_buffer(
        fixture,
        D3D12_HEAP_TYPE_READBACK,
        total_size,
        D3D12_RESOURCE_STATE_COPY_DEST);
    fixture.execute_and_wait([&](ID3D12GraphicsCommandList* command_list) {
        const D3D12_RESOURCE_BARRIER to_copy_source = transition_barrier(
            texture,
            initial_state,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
        command_list->ResourceBarrier(1, &to_copy_source);
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            D3D12_TEXTURE_COPY_LOCATION source{};
            source.pResource = texture;
            source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            source.SubresourceIndex = eye;

            D3D12_TEXTURE_COPY_LOCATION destination{};
            destination.pResource = readback.Get();
            destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            destination.PlacedFootprint = layouts[eye];
            command_list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        }
        const D3D12_RESOURCE_BARRIER restore_state = transition_barrier(
            texture,
            D3D12_RESOURCE_STATE_COPY_SOURCE,
            initial_state);
        command_list->ResourceBarrier(1, &restore_state);
    });

    void* mapped_memory = nullptr;
    const D3D12_RANGE read_range{0, static_cast<SIZE_T>(total_size)};
    require_hresult(
        readback->Map(0, &read_range, &mapped_memory),
        "ID3D12Resource::Map(readback)");
    const auto* mapped_bytes = static_cast<const std::byte*>(mapped_memory);
    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        require(expected[eye].size()==description.Width*description.Height*kBytesPerPixel,
            std::string(label)+" expected pattern extent differs from actual texture");
        for (UINT y = 0; y < description.Height; ++y) {
            const std::byte* actual =
                mapped_bytes + layouts[eye].Offset +
                static_cast<std::size_t>(y) * layouts[eye].Footprint.RowPitch;
            const std::uint8_t* wanted =
                expected[eye].data() +
                static_cast<std::size_t>(y) * description.Width * kBytesPerPixel;
            if (std::memcmp(actual, wanted, static_cast<std::size_t>(row_sizes[eye])) != 0) {
                std::size_t first_difference = 0;
                while (first_difference < row_sizes[eye] &&
                       actual[first_difference] ==
                           static_cast<std::byte>(wanted[first_difference])) {
                    ++first_difference;
                }
                const unsigned actual_value = first_difference < row_sizes[eye]
                    ? std::to_integer<unsigned>(actual[first_difference])
                    : 0U;
                const unsigned wanted_value = first_difference < row_sizes[eye]
                    ? wanted[first_difference]
                    : 0U;
                readback->Unmap(0, nullptr);
                fail(std::string(label) + " pixel mismatch at eye " +
                     std::to_string(eye) + ", row " + std::to_string(y) +
                     ", byte " + std::to_string(first_difference) +
                     ": actual=" + std::to_string(actual_value) +
                     " expected=" + std::to_string(wanted_value));
            }
        }
    }
    const D3D12_RANGE no_write{0, 0};
    readback->Unmap(0, &no_write);
}

void require_source_is_render_target(
    D3D12WarpFixture& fixture,
    ID3D12Resource* source) {
    D3D12_DESCRIPTOR_HEAP_DESC heap_description{};
    heap_description.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heap_description.NumDescriptors = 1;
    heap_description.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    ComPtr<ID3D12DescriptorHeap> rtv_heap;
    require_hresult(
        fixture.device()->CreateDescriptorHeap(
            &heap_description,
            IID_PPV_ARGS(rtv_heap.GetAddressOf())),
        "ID3D12Device::CreateDescriptorHeap(RTV)");

    D3D12_RENDER_TARGET_VIEW_DESC rtv_description{};
    rtv_description.Format = kFormat;
    rtv_description.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
    rtv_description.Texture2DArray.MipSlice = 0;
    rtv_description.Texture2DArray.FirstArraySlice = 0;
    rtv_description.Texture2DArray.ArraySize = kEyeCount;
    rtv_description.Texture2DArray.PlaneSlice = 0;
    fixture.device()->CreateRenderTargetView(
        source,
        &rtv_description,
        rtv_heap->GetCPUDescriptorHandleForHeapStart());

    fixture.execute_and_wait([&](ID3D12GraphicsCommandList* command_list) {
        constexpr FLOAT clear_color[4] = {0.125F, 0.25F, 0.5F, 1.0F};
        command_list->ClearRenderTargetView(
            rtv_heap->GetCPUDescriptorHandleForHeapStart(),
            clear_color,
            0,
            nullptr);
    });
}

void clear_depth_slices(
    D3D12WarpFixture& fixture,
    ID3D12Resource* source,
    const std::array<float, kEyeCount>& depths) {
    D3D12_DESCRIPTOR_HEAP_DESC heap_description{};
    heap_description.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    heap_description.NumDescriptors = kEyeCount;
    heap_description.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    ComPtr<ID3D12DescriptorHeap> dsv_heap;
    require_hresult(
        fixture.device()->CreateDescriptorHeap(
            &heap_description,
            IID_PPV_ARGS(dsv_heap.GetAddressOf())),
        "ID3D12Device::CreateDescriptorHeap(DSV)");

    const UINT descriptor_size =
        fixture.device()->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    const D3D12_CPU_DESCRIPTOR_HANDLE first_handle =
        dsv_heap->GetCPUDescriptorHandleForHeapStart();
    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        D3D12_DEPTH_STENCIL_VIEW_DESC dsv_description{};
        dsv_description.Format = kDepthFormat;
        dsv_description.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
        dsv_description.Flags = D3D12_DSV_FLAG_NONE;
        dsv_description.Texture2DArray.MipSlice = 0;
        dsv_description.Texture2DArray.FirstArraySlice = eye;
        dsv_description.Texture2DArray.ArraySize = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE handle = first_handle;
        handle.ptr += static_cast<SIZE_T>(eye) * descriptor_size;
        fixture.device()->CreateDepthStencilView(source, &dsv_description, handle);
    }

    fixture.execute_and_wait([&](ID3D12GraphicsCommandList* command_list) {
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            D3D12_CPU_DESCRIPTOR_HANDLE handle = first_handle;
            handle.ptr += static_cast<SIZE_T>(eye) * descriptor_size;
            command_list->ClearDepthStencilView(
                handle,
                D3D12_CLEAR_FLAG_DEPTH,
                depths[eye],
                0,
                0,
                nullptr);
        }
    });
}

void require_depth_readback_matches(
    D3D12WarpFixture& fixture,
    ID3D12Resource* texture,
    const std::array<float, kEyeCount>& expected,
    D3D12_RESOURCE_STATES initial_state = D3D12_RESOURCE_STATE_COMMON) {
    require(texture != nullptr, "depth history resource is null");
    const D3D12_RESOURCE_DESC description = texture->GetDesc();
    std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, kEyeCount> layouts{};
    std::array<UINT, kEyeCount> row_counts{};
    std::array<UINT64, kEyeCount> row_sizes{};
    UINT64 total_size = 0;
    get_copy_layouts(
        fixture.device(),
        description,
        &layouts,
        &row_counts,
        &row_sizes,
        &total_size);

    ComPtr<ID3D12Resource> readback = create_buffer(
        fixture,
        D3D12_HEAP_TYPE_READBACK,
        total_size,
        D3D12_RESOURCE_STATE_COPY_DEST);
    fixture.execute_and_wait([&](ID3D12GraphicsCommandList* command_list) {
        const D3D12_RESOURCE_BARRIER to_copy_source = transition_barrier(
            texture,
            initial_state,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
        command_list->ResourceBarrier(1, &to_copy_source);
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            D3D12_TEXTURE_COPY_LOCATION source{};
            source.pResource = texture;
            source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            source.SubresourceIndex = eye;

            D3D12_TEXTURE_COPY_LOCATION destination{};
            destination.pResource = readback.Get();
            destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            destination.PlacedFootprint = layouts[eye];
            command_list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
        }
        const D3D12_RESOURCE_BARRIER restore_state = transition_barrier(
            texture,
            D3D12_RESOURCE_STATE_COPY_SOURCE,
            initial_state);
        command_list->ResourceBarrier(1, &restore_state);
    });

    void* mapped_memory = nullptr;
    const D3D12_RANGE read_range{0, static_cast<SIZE_T>(total_size)};
    require_hresult(
        readback->Map(0, &read_range, &mapped_memory),
        "ID3D12Resource::Map(depth readback)");
    const auto* mapped_bytes = static_cast<const std::byte*>(mapped_memory);
    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        require(row_counts[eye] == kHeight, "unexpected depth readback row count");
        require(
            row_sizes[eye] == static_cast<UINT64>(kWidth) * sizeof(float),
            "unexpected depth readback row size");
        for (UINT y = 0; y < kHeight; ++y) {
            const std::byte* row =
                mapped_bytes + layouts[eye].Offset +
                static_cast<std::size_t>(y) * layouts[eye].Footprint.RowPitch;
            for (UINT x = 0; x < kWidth; ++x) {
                float actual = 0.0F;
                std::memcpy(&actual, row + static_cast<std::size_t>(x) * sizeof(float), sizeof(actual));
                if (std::fabs(actual - expected[eye]) > 1.0e-6F) {
                    readback->Unmap(0, nullptr);
                    fail(
                        "depth pixel mismatch at eye " + std::to_string(eye) +
                        ", x " + std::to_string(x) + ", y " + std::to_string(y));
                }
            }
        }
    }
    const D3D12_RANGE no_write{0, 0};
    readback->Unmap(0, &no_write);
}

struct CaptureResources {
    ComPtr<ID3D12Resource> resource;
    ComPtr<ID3D12Fence> fence;
    xrfg::D3D12HistoryConsumerLease lease{};
};

[[nodiscard]] CaptureResources acquire_capture_for_inspection(
    xrfg::D3D12SwapchainHistory& history,
    const xrfg::D3D12HistoryCaptureTicket& ticket) {
    ID3D12Resource* raw_resource = nullptr;
    ID3D12Fence* raw_fence = nullptr;
    xrfg::D3D12HistoryConsumerLease lease{};
    require(
        operation_succeeded(history.acquire_consumer(
            ticket,
            &lease,
            &raw_resource,
            &raw_fence)),
        "acquire_consumer rejected a current ticket");
    require(raw_resource != nullptr, "acquire_consumer returned a null texture");
    require(raw_fence != nullptr, "acquire_consumer returned a null fence");

    CaptureResources resources;
    resources.resource.Attach(raw_resource);
    resources.fence.Attach(raw_fence);
    resources.lease = lease;
    return resources;
}

void retire_completed_inspection(
    D3D12WarpFixture& fixture,
    xrfg::D3D12SwapchainHistory& history,
    const CaptureResources& resources) {
    ComPtr<ID3D12Fence> completed_fence;
    require_hresult(
        fixture.device()->CreateFence(
            0,
            D3D12_FENCE_FLAG_NONE,
            IID_PPV_ARGS(completed_fence.GetAddressOf())),
        "ID3D12Device::CreateFence(completed consumer)");
    require_hresult(
        completed_fence->Signal(1),
        "ID3D12Fence::Signal(completed consumer)");
    require(
        operation_succeeded(history.retire_consumer(resources.lease, completed_fence.Get(), 1)),
        "completed consumer lease retirement failed");
}

void require_private_resource_shape(
    ID3D12Resource* source,
    ID3D12Resource* history_resource) {
    require(source != nullptr && history_resource != nullptr, "cannot compare null resources");
    require(source != history_resource, "history aliases an application swapchain image");
    auto expected_description = source->GetDesc();
    expected_description.Flags = static_cast<D3D12_RESOURCE_FLAGS>(
        expected_description.Flags & ~(D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE |
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS));
    if (expected_description.SampleDesc.Count == 1 &&
        (expected_description.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) == 0) {
        expected_description.Flags |= D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
    }
    require(
        same_description(expected_description, history_resource->GetDesc()),
        "private history texture description does not match the source");

    D3D12_HEAP_PROPERTIES properties{};
    D3D12_HEAP_FLAGS flags{};
    require_hresult(
        history_resource->GetHeapProperties(&properties, &flags),
        "ID3D12Resource::GetHeapProperties(history)");
    require(properties.Type == D3D12_HEAP_TYPE_DEFAULT, "history texture is not on a DEFAULT heap");
    constexpr D3D12_HEAP_FLAGS kExternallyVisibleHeapFlags =
        D3D12_HEAP_FLAG_SHARED |
        D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER |
        D3D12_HEAP_FLAG_HARDWARE_PROTECTED;
    require(
        (flags & kExternallyVisibleHeapFlags) == D3D12_HEAP_FLAG_NONE,
        "history texture is shared, cross-adapter, or hardware-protected");
}

// WARP returns a per-adapter device singleton, so an actual second canonical
// WARP device is not a portable fixture. This UNUSED metadata resource forwards
// its real descriptor/COM lifetime but deliberately cannot expose a device.
// It is never copied, submitted, or consumed as AFW color (snapshot_output=false).
class UnusedColorMetadataProxy final : public ID3D12Resource {
public:
    explicit UnusedColorMetadataProxy(ID3D12Resource* resource) : resource_(resource) {}
    LONG device_queries() noexcept { return InterlockedCompareExchange(&device_queries_, 0, 0); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(ID3D12Object) ||
            iid == __uuidof(ID3D12DeviceChild) || iid == __uuidof(ID3D12Pageable) || iid == __uuidof(ID3D12Resource)) {
            *object = static_cast<ID3D12Resource*>(this); AddRef(); return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&references_)); }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto left = InterlockedDecrement(&references_);
        if (!left) delete this;
        return static_cast<ULONG>(left);
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT* size, void* data) override {
        return resource_->GetPrivateData(guid, size, data);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT size, const void* data) override {
        return resource_->SetPrivateData(guid, size, data);
    }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown* data) override {
        return resource_->SetPrivateDataInterface(guid, data);
    }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR name) override { return resource_->SetName(name); }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID, void** device) override {
        InterlockedIncrement(&device_queries_);
        if (!device) return E_POINTER;
        *device = nullptr; return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE Map(UINT subresource, const D3D12_RANGE* range, void** data) override {
        return resource_->Map(subresource, range, data);
    }
    void STDMETHODCALLTYPE Unmap(UINT subresource, const D3D12_RANGE* range) override { resource_->Unmap(subresource, range); }
    D3D12_RESOURCE_DESC STDMETHODCALLTYPE GetDesc() override { return resource_->GetDesc(); }
    D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE GetGPUVirtualAddress() override { return resource_->GetGPUVirtualAddress(); }
    HRESULT STDMETHODCALLTYPE WriteToSubresource(UINT subresource, const D3D12_BOX* box, const void* data,
        UINT row_pitch, UINT depth_pitch) override {
        return resource_->WriteToSubresource(subresource, box, data, row_pitch, depth_pitch);
    }
    HRESULT STDMETHODCALLTYPE ReadFromSubresource(void* data, UINT row_pitch, UINT depth_pitch,
        UINT subresource, const D3D12_BOX* box) override {
        return resource_->ReadFromSubresource(data, row_pitch, depth_pitch, subresource, box);
    }
    HRESULT STDMETHODCALLTYPE GetHeapProperties(D3D12_HEAP_PROPERTIES* properties, D3D12_HEAP_FLAGS* flags) override {
        return resource_->GetHeapProperties(properties, flags);
    }
private:
    ComPtr<ID3D12Resource> resource_;
    volatile LONG references_{1}, device_queries_{};
};

#include "d3d12_reported_device_alias.hpp"

class QueueWithReportedDeviceAlias final : public ID3D12CommandQueue {
public:
    std::function<void(ID3D12Fence*,UINT64)> after_signal;
    std::function<void()> after_execute;
    QueueWithReportedDeviceAlias(ID3D12CommandQueue* native, ID3D12Device* reported,
        bool exposes_native = false)
        : native_(native), reported_(reported), exposes_native_(exposes_native) {}
    LONG device_queries() noexcept { return InterlockedCompareExchange(&device_queries_, 0, 0); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override {
        if (!object) return E_POINTER;
        *object = nullptr;
        if (exposes_native_ && iid == xrfg::d3d_native::streamline_native_guid)
            return native_->QueryInterface(__uuidof(ID3D12CommandQueue), object);
        if (iid != __uuidof(IUnknown) && iid != __uuidof(ID3D12Object) &&
            iid != __uuidof(ID3D12DeviceChild) && iid != __uuidof(ID3D12Pageable) &&
            iid != __uuidof(ID3D12CommandQueue)) return E_NOINTERFACE;
        *object = static_cast<ID3D12CommandQueue*>(this); AddRef(); return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&references_)); }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto left = InterlockedDecrement(&references_); if (!left) delete this;
        return static_cast<ULONG>(left);
    }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID guid, UINT* size, void* data) override { return native_->GetPrivateData(guid, size, data); }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID guid, UINT size, const void* data) override { return native_->SetPrivateData(guid, size, data); }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID guid, const IUnknown* data) override { return native_->SetPrivateDataInterface(guid, data); }
    HRESULT STDMETHODCALLTYPE SetName(LPCWSTR name) override { return native_->SetName(name); }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID iid, void** device) override {
        InterlockedIncrement(&device_queries_); return reported_->QueryInterface(iid, device);
    }
    void STDMETHODCALLTYPE UpdateTileMappings(ID3D12Resource* r, UINT n, const D3D12_TILED_RESOURCE_COORDINATE* c,
        const D3D12_TILE_REGION_SIZE* s, ID3D12Heap* h, UINT nr, const D3D12_TILE_RANGE_FLAGS* f,
        const UINT* o, const UINT* t, D3D12_TILE_MAPPING_FLAGS flags) override { native_->UpdateTileMappings(r, n, c, s, h, nr, f, o, t, flags); }
    void STDMETHODCALLTYPE CopyTileMappings(ID3D12Resource* d, const D3D12_TILED_RESOURCE_COORDINATE* dc,
        ID3D12Resource* s, const D3D12_TILED_RESOURCE_COORDINATE* sc, const D3D12_TILE_REGION_SIZE* z,
        D3D12_TILE_MAPPING_FLAGS f) override { native_->CopyTileMappings(d, dc, s, sc, z, f); }
    void STDMETHODCALLTYPE ExecuteCommandLists(UINT n, ID3D12CommandList* const* l) override { native_->ExecuteCommandLists(n, l);if(after_execute)after_execute(); }
    void STDMETHODCALLTYPE SetMarker(UINT m, const void* d, UINT n) override { native_->SetMarker(m, d, n); }
    void STDMETHODCALLTYPE BeginEvent(UINT m, const void* d, UINT n) override { native_->BeginEvent(m, d, n); }
    void STDMETHODCALLTYPE EndEvent() override { native_->EndEvent(); }
    HRESULT STDMETHODCALLTYPE Signal(ID3D12Fence* f, UINT64 v) override { const auto hr=native_->Signal(f,v);if(SUCCEEDED(hr)&&after_signal)after_signal(f,v);return hr; }
    HRESULT STDMETHODCALLTYPE Wait(ID3D12Fence* f, UINT64 v) override { return native_->Wait(f, v); }
    HRESULT STDMETHODCALLTYPE GetTimestampFrequency(UINT64* f) override { return native_->GetTimestampFrequency(f); }
    HRESULT STDMETHODCALLTYPE GetClockCalibration(UINT64* g, UINT64* c) override { return native_->GetClockCalibration(g, c); }
    D3D12_COMMAND_QUEUE_DESC STDMETHODCALLTYPE GetDesc() override { return native_->GetDesc(); }
private:
    ComPtr<ID3D12CommandQueue> native_;
    ComPtr<ID3D12Device> reported_;
    bool exposes_native_{};
    volatile LONG references_{1}, device_queries_{};
};

void test_public_video_allocation_owner(D3D12WarpFixture& fixture) {
    ComPtr<ID3D12Device> hardware;
    require_hresult(D3D12CreateDevice(nullptr,D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&hardware)),"public video hardware device");
    ComPtr<ID3D12VideoDevice2> video;
    require_hresult(hardware.As(&video),"public native video interface available");
    ComPtr<ReportedDeviceAlias> proxy;
    proxy.Attach(new ReportedDeviceAlias(hardware.Get(),false,true));
    IUnknown* legacy{};
    require(xrfg::d3d_native::get_borrowed(proxy.Get(),&legacy)&&legacy==proxy.Get(),
        "REAL VR unsupported-proxy counterfactual lost");
    D3D12_COMMAND_QUEUE_DESC desc{};desc.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> old_queue;
    require_hresult(proxy->CreateCommandQueue(&desc,IID_PPV_ARGS(&old_queue)),"legacy proxy queue creation");
    require(proxy->intercepted_queues==1,"legacy queue did not enter proxy");
    ComPtr<ID3D12Device> owner;
    require_hresult(xrfg::d3d_native::allocation_owner(proxy.Get(),owner),"public video exact allocation owner");
    require(owner.Get()==hardware.Get()&&d3d_owner::same(proxy.Get(),owner.Get()),"unverified backing admitted");
    for(unsigned repeat=0;repeat<32;++repeat) {
        ComPtr<ID3D12Device> retained;
        require_hresult(xrfg::d3d_native::allocation_owner(proxy.Get(),retained),"cached verified owner");
        require(retained.Get()==hardware.Get(),"cached allocation changed owner");
    }
    require(proxy->public_video_queries==1,"video interface queried repeatedly per frame");
    ComPtr<ReportedDeviceAlias> wrong_backing;
    wrong_backing.Attach(new ReportedDeviceAlias(fixture.device(),false,true,hardware.Get()));
    ComPtr<ID3D12Device> rejected=hardware;
    require(xrfg::d3d_native::allocation_owner(wrong_backing.Get(),rejected)==E_INVALIDARG&&!rejected,
        "public video interface on a different backing device was accepted");
    ComPtr<ID3D12CommandQueue> refused_probe;
    require(xrfg::probe_luke_producer_queue(wrong_backing.Get(),refused_probe)==E_INVALIDARG && !refused_probe,
        "producer probe accepted a public video owner on another backing device");
    require(xrfg::probe_luke_producer_queue(wrong_backing.Get(),refused_probe,
        xrfg::LukeProducerQueueFactory::observed)==E_INVALIDARG && !refused_probe,
        "observed factory probe admitted another allocation backing");
    ComPtr<ID3D12CommandQueue> execution;
    require_hresult(xrfg::probe_luke_producer_queue(proxy.Get(),execution),"unproxied native producer probe");
    require(proxy->intercepted_queues==1,"private creation still entered wrapper");
    ComPtr<ID3D12Device> execution_owner;
    require_hresult(execution->GetDevice(IID_PPV_ARGS(&execution_owner)),"private queue device");
    require(execution_owner.Get()==hardware.Get(),"private execution changed allocation owner");
    ComPtr<ID3D12Fence> fence;
    require_hresult(owner->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&fence)),"native owner fence");
    require_hresult(execution->Signal(fence.Get(),1),"unproxied GPU work");
    HANDLE event=CreateEventW(nullptr,FALSE,FALSE,nullptr);require(event!=nullptr,"native owner event");
    const auto signaled=fence->SetEventOnCompletion(1,event);
    const auto waited=SUCCEEDED(signaled)?WaitForSingleObject(event,5000):WAIT_FAILED;CloseHandle(event);
    require(SUCCEEDED(signaled)&&waited==WAIT_OBJECT_0,"unproxied execution did not complete");
    require_hresult(xrfg::d3d_native::allocation_owner(owner.Get(),owner),"same-input owner normalization");
    require(owner.Get()==hardware.Get(),"normalization changed known native identity");
    std::cout<<"Public video device: old proxy intercepts queue, exact native owner bypasses it; real GPU fence completes PASS\n";
}

void test_protected_guide_snapshots(D3D12WarpFixture& fixture) {
    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::retire_disabled_dlss_motion_vector_resources();
    xrfg::configure_dlss_motion_vector_tracking(true);
    auto color = create_source_texture(fixture);
    auto motion = create_source_texture(fixture);
    auto depth = create_source_texture(fixture);
    std::vector<std::shared_ptr<const xrfg::DlssMotionVectorFrame>> held;
    std::shared_ptr<const xrfg::DlssMotionVectorFrame> published;
    std::uint64_t production_sequence{};
    const auto publish = [&](unsigned n, bool reset = false,bool submit_receipt=true) {
        upload_pattern(fixture, motion.Get(), make_pattern(static_cast<std::uint8_t>(n * 13)));
        upload_pattern(fixture, depth.Get(), make_pattern(static_cast<std::uint8_t>(n * 17)));
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
            xrfg::DlssMotionVectorPublication p;
            p.stream = 90028; p.output = color.Get(); p.motion_vectors = motion.Get();
            p.depth = depth.Get(); p.producer_queue = fixture.queue(); p.producer_command_list = list;
            p.output_width = p.motion_width = p.depth_width = kWidth;
            p.output_height = p.motion_height = p.depth_height = kHeight;
            p.resource_state = p.depth_resource_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
            p.protect_snapshot_lifetime = true;
            p.reset = reset;
            p.camera_frame_token_valid = true; p.camera_frame_token = n * 7;
            p.native_production_sequence = ++production_sequence;
            p.raw_camera_motion_included = n % 2;
            for (unsigned i=0;i<4;++i) p.raw_clip_to_previous_clip[i*5]=p.raw_previous_clip_to_clip[i*5]=1;
            p.raw_clip_to_previous_clip[12]=float(n)*.25F;
            p.raw_previous_clip_to_clip[12]=-float(n)*.25F;
            published = xrfg::publish_dlss_motion_vectors(p);
        },submit_receipt);
        const auto resolved = xrfg::resolve_dlss_motion_vectors(1, fixture.queue());
        require(resolved && resolved->eye_count == 1 && resolved->eyes[0], "protected guide resolution");
        return resolved->eyes[0];
    };
    constexpr unsigned snapshot_capacity = 16;
    for (unsigned n = 1; n <= snapshot_capacity; ++n) {
        // Preserve the explicit cross-queue ownership counterfactual below:
        // actual GPU copies finish, but n3/n4 have no admitted receipt yet.
        auto frame = publish(n,false,n!=3 && n!=4);
        require(frame->motion_allocation && frame->depth_allocation &&
            frame->motion_allocation->resource.Get()==frame->motion_vectors.Get() &&
            frame->depth_allocation->resource.Get()==frame->depth.Get() &&
            frame->motion_allocation->device.Get()==fixture.device() &&
            frame->depth_allocation->device.Get()==fixture.device(),
            "protected publisher lost exact motion/depth allocation bindings");
        require(published && published->publication == frame->publication &&
            published->color_origin_token != 0 &&
            published->color_origin_token == frame->color_origin_token &&
            published->serial == n && frame->motion_retention && frame->depth_retention &&
            frame->camera_frame_token_valid && frame->camera_frame_token == n * 7 &&
            frame->native_production_sequence == n,
            "protected guide lost provenance/lifetime");
        for (const auto& old : held) require(old->color_origin_token < frame->color_origin_token &&
            old->motion_vectors.Get() != frame->motion_vectors.Get() &&
            old->depth.Get() != frame->depth.Get(), "publisher overwrote a retained snapshot");
        held.push_back(std::move(frame));
    }
    const auto first_publication = held[0]->publication;
    const auto last_origin_token = held.back()->color_origin_token;
    {
        const auto selected = xrfg::resolve_luke_guide_token(
            held[3]->color_origin_token, fixture.queue(), fixture.device());
        require(selected && selected->publication == held[3]->publication &&
            selected->color_origin_token == held[3]->color_origin_token &&
            selected->serial == 4 && selected->previous_serial == 2 &&
            selected->previous_opposite_guide &&
            selected->previous_opposite_guide->publication == held[2]->publication &&
            selected->camera_frame_token == 28 &&
            selected->previous_opposite_guide->camera_frame_token == 21 &&
            selected->native_production_sequence == 4 &&
            selected->previous_opposite_guide->native_production_sequence == 3,
            "color origin did not resolve its exact retained guide and N-1 camera");
        require(selected->previous_same_native_camera &&
            selected->previous_same_native_camera->publication == held[1]->publication &&
            selected->previous_same_native_camera->serial == 2 &&
            selected->previous_same_native_camera->token == 14 &&
            selected->previous_same_native_camera->native_production_sequence == 2 &&
            selected->previous_same_native_camera->valid ==
                xrfg::dlss_native_camera_history(*held[1]).valid,
            "color origin borrowed or synthesized the N-2 native camera");
        require(!selected->previous_same_guide,
            "evicted native N-2 was substituted with a newer camera");
        require(selected->raw_camera_motion_included == 0 &&
            selected->raw_clip_to_previous_clip[12] == 1.0F &&
            selected->raw_previous_clip_to_clip[12] == -1.0F &&
            held.back()->raw_clip_to_previous_clip[12] == 4.0F,
            "older color borrowed newer producer-declared motion history");
        require_readback_matches(fixture, selected->motion_vectors.Get(), make_pattern(52),
            "exact older origin MV", selected->resource_state);
        require_readback_matches(fixture, selected->depth.Get(), make_pattern(68),
            "exact older origin depth", selected->depth_resource_state);
        require(!xrfg::resolve_luke_guide_token(0, fixture.queue(), fixture.device()) &&
            !xrfg::resolve_luke_guide_token(held.back()->color_origin_token + 1, fixture.queue(), fixture.device()) &&
            !xrfg::resolve_luke_guide_token(held[0]->color_origin_token, fixture.queue(), fixture.device()) &&
            !xrfg::resolve_luke_guide_token(held[1]->color_origin_token, fixture.queue(), fixture.device()) &&
            !xrfg::resolve_luke_guide_token(held[2]->color_origin_token, fixture.queue(), fixture.device()),
            "unknown, evicted, or missing N-1 origin fell back to the stream head");

        // Ghost F11: exact colors at age 5/6 were rejected by the old six-entry
        // history despite a valid barcode. Check both current and N-1 GPU data,
        // not merely successful lookup or substitution with the latest guide.
        for (unsigned age : {5U, 6U}) {
            const auto index = snapshot_capacity - 1 - age;
            const auto delayed = xrfg::resolve_luke_guide_token(
                held[index]->color_origin_token, fixture.queue(), fixture.device());
            require(delayed && delayed->publication == held[index]->publication &&
                delayed->color_origin_token == held[index]->color_origin_token &&
                delayed->previous_opposite_guide &&
                delayed->previous_opposite_guide->publication == held[index - 1]->publication &&
                delayed->camera_frame_token == (index + 1) * 7 &&
                delayed->previous_opposite_guide->camera_frame_token == index * 7,
                "age 5/6 exact origin lost its own N-1 guide/camera");
            // No AFW evaluations occurred between these token lookups. Depth
            // still needs native N-2, not the earlier selected color history.
            require(delayed->previous_same_guide &&
                delayed->previous_same_guide->publication == held[index - 2]->publication &&
                delayed->previous_same_guide->camera_frame_token == (index - 1) * 7 &&
                !delayed->previous_same_guide->previous_same_guide &&
                !delayed->previous_same_guide->previous_opposite_guide,
                "skipped AFW lookups changed native N-2 or retained a recursive chain");
            require_readback_matches(fixture, delayed->previous_same_guide->motion_vectors.Get(),
                make_pattern(static_cast<std::uint8_t>((index - 1) * 13)),
                "delayed native N-2 MV", delayed->previous_same_guide->resource_state);
            require_readback_matches(fixture, delayed->motion_vectors.Get(),
                make_pattern(static_cast<std::uint8_t>((index + 1) * 13)),
                "delayed exact MV", delayed->resource_state);
            require_readback_matches(fixture, delayed->depth.Get(),
                make_pattern(static_cast<std::uint8_t>((index + 1) * 17)),
                "delayed exact depth", delayed->depth_resource_state);
            require_readback_matches(fixture, delayed->previous_opposite_guide->motion_vectors.Get(),
                make_pattern(static_cast<std::uint8_t>(index * 13)),
                "delayed N-1 MV", delayed->previous_opposite_guide->resource_state);
            require_readback_matches(fixture, delayed->previous_opposite_guide->depth.Get(),
                make_pattern(static_cast<std::uint8_t>(index * 17)),
                "delayed N-1 depth", delayed->previous_opposite_guide->depth_resource_state);
        }

        D3D12_COMMAND_QUEUE_DESC queue_description{};
        queue_description.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        ComPtr<ID3D12CommandQueue> consumer_queue;
        require_hresult(fixture.device()->CreateCommandQueue(&queue_description,
            IID_PPV_ARGS(&consumer_queue)), "origin consumer queue");
        require(!xrfg::resolve_luke_guide_token(held[3]->color_origin_token, consumer_queue.Get(), fixture.device()),
            "unsubmitted origin was admitted on another queue");
        ID3D12CommandList* submitted[] = {
            held[2]->producer_command_list.Get(), held[3]->producer_command_list.Get()};
        xrfg::report_dlss_motion_vector_submission(fixture.queue(), 2, submitted);
        const auto stamped = xrfg::resolve_luke_guide_token(
            held[3]->color_origin_token, consumer_queue.Get(), fixture.device());
        require(stamped && stamped->producer_fence && stamped->producer_fence_value != 0 &&
            stamped->color_origin_token == held[3]->color_origin_token &&
            stamped->previous_opposite_guide->color_origin_token == held[2]->color_origin_token &&
            stamped->previous_opposite_guide->producer_fence_value != 0 &&
            held[3]->producer_fence_value == 0 && selected->producer_fence_value == 0,
            "submission did not stamp older retained guides immutably");
    }
    const auto snapshot_state = held[0]->resource_state;
    require_readback_matches(fixture, held[0]->motion_vectors.Get(), make_pattern(13), "old MV after sixteen publications", snapshot_state);
    require_readback_matches(fixture, held[0]->depth.Get(), make_pattern(17), "old depth after sixteen publications", snapshot_state);
    Microsoft::WRL::ComPtr<ID3D12Fence> reader_fence;
    require_hresult(fixture.device()->CreateFence(0, D3D12_FENCE_FLAG_NONE,
        IID_PPV_ARGS(&reader_fence)), "protected snapshot reader fence");
    held[0]->motion_retention->begin_gpu_read();
    held[0]->depth_retention->begin_gpu_read();
    require_hresult(held[0]->motion_retention->retire_gpu_read(reader_fence.Get(), 1), "retire MV reader");
    require_hresult(held[0]->depth_retention->retire_gpu_read(reader_fence.Get(), 1), "retire depth reader");
    const auto first_motion = held[0]->motion_vectors;
    const auto first_depth = held[0]->depth;
    held[0].reset(); // no CPU frame owner; unfinished GPU read MUST still pin it
    const auto failures = xrfg::dlss_motion_vector_statistics().snapshot_failures;
    require(publish(17)->publication == first_publication + 15 && !published &&
        xrfg::dlss_motion_vector_statistics().snapshot_failures == failures + 1,
        "full pool reused a GPU-in-flight snapshot");
    require_readback_matches(fixture, first_motion.Get(), make_pattern(13), "busy MV remains unchanged", snapshot_state);
    require_readback_matches(fixture, first_depth.Get(), make_pattern(17), "busy depth remains unchanged", snapshot_state);
    require_hresult(reader_fence->Signal(1), "complete protected snapshot read");
    const auto recycled = publish(17);
    require(published && recycled->publication == first_publication + 16 &&
        recycled->color_origin_token > last_origin_token + 1 &&
        recycled->native_production_sequence == 18 &&
        held.back()->native_production_sequence == 16 &&
        recycled->motion_vectors.Get() == first_motion.Get() &&
        recycled->depth.Get() == first_depth.Get(), "completed unowned snapshot not recycled");
    require_readback_matches(fixture, recycled->motion_vectors.Get(), make_pattern(221), "recycled MV", snapshot_state);
    held.clear();
    const auto reset = publish(10, true);
    const auto reset_metadata=xrfg::luke_native_origin_metadata(reset->color_origin_token,fixture.device());
    require(reset_metadata&&reset_metadata->epoch==reset->epoch&&reset_metadata->serial==1&&
        xrfg::luke_native_stream_reset(reset->stream,recycled->epoch,fixture.device()),
        "ordinary non-GTA native reset preflight remained title-restricted");
    require(reset->publication == recycled->publication + 1 && reset->serial == 1 &&
        reset->color_origin_token > recycled->color_origin_token &&
        !xrfg::resolve_luke_guide_token(recycled->color_origin_token, fixture.queue(), fixture.device()) &&
        !xrfg::resolve_luke_guide_token(reset->color_origin_token, fixture.queue(), fixture.device()),
        "reset retained an old origin or inferred its missing opposite guide");
    const auto after_reset = publish(11);
    const auto reset_join = xrfg::resolve_luke_guide_token(after_reset->color_origin_token, fixture.queue(), fixture.device());
    require(reset_join && reset_join->epoch == reset->epoch &&
        reset_join->previous_opposite_guide->publication == reset->publication &&
        !reset_join->previous_same_guide,
        "reset epoch did not join its exact consecutive origin");
    xrfg::invalidate_dlss_motion_vector_stream_history(90028);
    require(!xrfg::resolve_luke_guide_token(after_reset->color_origin_token,fixture.queue(),fixture.device()),
        "failed native SR left its old temporal epoch resolvable");
    require_readback_matches(fixture,reset_join->motion_vectors.Get(),make_pattern(143),
        "native failure preserved retained in-flight MV",reset_join->resource_state);
    require_readback_matches(fixture,reset_join->depth.Get(),make_pattern(187),
        "native failure preserved retained in-flight depth",reset_join->depth_resource_state);
    const auto after_native_failure=publish(12);
    require(after_native_failure->epoch==after_reset->epoch+1 && after_native_failure->serial==1 &&
        after_native_failure->native_production_sequence==production_sequence &&
        !xrfg::resolve_luke_guide_token(after_native_failure->color_origin_token,fixture.queue(),fixture.device()),
        "native SR failure did not restart exact temporal history");
    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::retire_disabled_dlss_motion_vector_resources();
    xrfg::configure_dlss_motion_vector_tracking(true);
    const auto restarted = publish(12);
    require(restarted->publication > after_reset->publication && restarted->serial == 1 &&
        restarted->color_origin_token > after_reset->color_origin_token &&
        !xrfg::resolve_luke_guide_token(after_reset->color_origin_token, fixture.queue(), fixture.device()),
        "tracking restart reused a color-carried origin identity");
    xrfg::retire_dlss_motion_vector_stream(90028);
    const auto replaced_stream = publish(12);
    require(replaced_stream->serial == 1 &&
        replaced_stream->color_origin_token > restarted->color_origin_token &&
        !xrfg::resolve_luke_guide_token(restarted->color_origin_token, fixture.queue(), fixture.device()),
        "retired stream recreated a previous process token");
    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::retire_disabled_dlss_motion_vector_resources();
    {
        xrfg::configure_dlss_motion_vector_tracking(true);
        ComPtr<UnusedColorMetadataProxy> unused_color;
        unused_color.Attach(new UnusedColorMetadataProxy(color.Get()));
        std::shared_ptr<const xrfg::DlssMotionVectorFrame> exact_frame;
        for (unsigned n = 1; n <= 2; ++n) {
            fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
                xrfg::DlssMotionVectorPublication p;
                p.stream = 90033; p.output = unused_color.Get(); p.snapshot_output = false;
                p.motion_vectors = motion.Get(); p.depth = depth.Get();
                p.producer_queue = fixture.queue(); p.producer_command_list = list;
                p.verified_producer_device = fixture.device();
                p.output_width = p.motion_width = p.depth_width = kWidth;
                p.output_height = p.motion_height = p.depth_height = kHeight;
                p.resource_state = p.depth_resource_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
                p.protect_snapshot_lifetime = true;
                exact_frame = xrfg::publish_dlss_motion_vectors(p);
            },false); // the proxy-owner negative test supplies its receipt explicitly
            require(exact_frame != nullptr, "unused original metadata blocked protected publication");
        }
        require(unused_color->device_queries() == 0, "publisher queried an unsnapshotted unused color device");
        const auto joined = xrfg::resolve_luke_guide_token(exact_frame->color_origin_token, fixture.queue(), fixture.device());
        require(joined && joined->publication == exact_frame->publication &&
            joined->previous_opposite_guide && joined->motion_retention && joined->depth_retention,
            "exact AFW origin rejected unused original color device metadata");
        require(unused_color->device_queries() == 0,
            "exact AFW origin consulted original color instead of owned MV/depth");
        require_readback_matches(fixture, joined->motion_vectors.Get(), make_pattern(156),
            "owned MV with unusable original device metadata", joined->resource_state);
        require_readback_matches(fixture, joined->depth.Get(), make_pattern(204),
            "owned depth with unusable original device metadata", joined->depth_resource_state);

        ComPtr<ReportedDeviceAlias> device_alias;
        device_alias.Attach(new ReportedDeviceAlias(fixture.device()));
        ComPtr<QueueWithReportedDeviceAlias> queue_alias;
        queue_alias.Attach(new QueueWithReportedDeviceAlias(fixture.queue(), device_alias.Get()));
        ComPtr<ID3D12Device> reported;
        require_hresult(queue_alias->GetDevice(IID_PPV_ARGS(&reported)), "proxy queue reported device");
        ComPtr<IUnknown> native_identity, reported_identity;
        require_hresult(fixture.device()->QueryInterface(IID_PPV_ARGS(&native_identity)), "native device identity");
        require_hresult(reported.As(&reported_identity), "proxy device identity");
        const auto native_luid = fixture.device()->GetAdapterLuid();
        const auto reported_luid = reported->GetAdapterLuid();
        require(native_identity.Get() != reported_identity.Get() &&
            native_luid.HighPart == reported_luid.HighPart && native_luid.LowPart == reported_luid.LowPart,
            "reported-device regression requires distinct identity on the SAME adapter");
        require(!xrfg::resolve_luke_guide_token(exact_frame->color_origin_token, queue_alias.Get(), fixture.device()),
            "native consumer alias bypassed the required crossqueue submission fence");
        ID3D12CommandList* submitted[] = {joined->previous_opposite_guide->producer_command_list.Get(),
            joined->producer_command_list.Get()};
        xrfg::report_dlss_motion_vector_submission(fixture.queue(), 2, submitted);
        const auto queries_before = queue_alias->device_queries();
        const auto alias_join = xrfg::resolve_luke_guide_token(
            exact_frame->color_origin_token, queue_alias.Get(), fixture.device());
        require(alias_join && alias_join->producer_fence &&
            alias_join->publication == exact_frame->publication && alias_join->previous_opposite_guide &&
            alias_join->motion_snapshot_device.Get() == fixture.device() &&
            alias_join->depth_snapshot_device.Get() == fixture.device(),
            "reported proxy identity rejected the explicit native snapshot owner");
        const auto backed_join=xrfg::resolve_luke_guide_token(exact_frame->color_origin_token,queue_alias.Get(),device_alias.Get());
        require(backed_join && backed_join->publication==exact_frame->publication &&
            backed_join->previous_opposite_guide->publication==alias_join->previous_opposite_guide->publication,
            "verified consumer alias rejected the exact current/previous token snapshots");
        class UnprovedOriginOwner final:public ReportedDeviceAlias {
        public:
            using ReportedDeviceAlias::ReportedDeviceAlias;
            HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID,UINT*,void*) override {return DXGI_ERROR_NOT_FOUND;}
            HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID,UINT,const void*) override {return S_OK;}
        };
        ComPtr<UnprovedOriginOwner> unproved;unproved.Attach(new UnprovedOriginOwner(fixture.device()));
        require(!xrfg::resolve_luke_guide_token(exact_frame->color_origin_token,queue_alias.Get(),unproved.Get()) &&
            !xrfg::resolve_luke_guide_token(exact_frame->color_origin_token, queue_alias.Get(), nullptr),
            "unproved SAME-adapter device or missing explicit owner admitted snapshots");
        require(queue_alias->device_queries() == queries_before,
            "exact-origin resolver queried the unreliable reported queue device");
        require_readback_matches(fixture, alias_join->motion_vectors.Get(), make_pattern(156),
            "native owner through reported-device alias", alias_join->resource_state);

        // Optional real different-adapter consumer: no additional WARP singleton
        // or fake device. Existing same-device crossqueue/fence tests above remain.
        ComPtr<IDXGIFactory6> consumer_factory;
        require_hresult(CreateDXGIFactory1(IID_PPV_ARGS(&consumer_factory)), "foreign consumer factory");
        ComPtr<ID3D12Device> foreign_device;
        for (UINT index = 0; !foreign_device; ++index) {
            ComPtr<IDXGIAdapter1> adapter;
            const HRESULT enumeration = consumer_factory->EnumAdapters1(index, &adapter);
            if (enumeration == DXGI_ERROR_NOT_FOUND) break;
            require_hresult(enumeration, "foreign consumer adapter");
            DXGI_ADAPTER_DESC1 description{};
            require_hresult(adapter->GetDesc1(&description), "foreign consumer adapter description");
            if (description.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
            static_cast<void>(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0,
                IID_PPV_ARGS(&foreign_device)));
        }
        if (foreign_device) {
            ComPtr<IUnknown> foreign_identity, producer_identity;
            require_hresult(foreign_device.As(&foreign_identity), "foreign consumer identity");
            require_hresult(fixture.device()->QueryInterface(IID_PPV_ARGS(&producer_identity)), "native producer identity");
            require(foreign_identity.Get() != producer_identity.Get(), "negative consumer device is not distinct");
            D3D12_COMMAND_QUEUE_DESC description{}; description.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            ComPtr<ID3D12CommandQueue> foreign_queue;
            require_hresult(foreign_device->CreateCommandQueue(&description, IID_PPV_ARGS(&foreign_queue)), "foreign consumer queue");
            require(!xrfg::resolve_luke_guide_token(exact_frame->color_origin_token, foreign_queue.Get(), foreign_device.Get()),
                "foreign consumer device admitted native MV/depth snapshots");
        } else {
            std::cout << "Protected guide foreign-device negative: skipped (WARP-only host)\n";
        }
        require(unused_color->device_queries() == 0, "foreign consumer caused irrelevant original color device query");
        xrfg::configure_dlss_motion_vector_tracking(false);
        xrfg::retire_disabled_dlss_motion_vector_resources();
    }
    std::cout << "Protected guides: bounded exact origins, immutable submission, reset rejection, CPU/GPU pins, unused-output independence\n";
}

void test_luke_multi_handle_origins(D3D12WarpFixture& fixture) {
    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::retire_disabled_dlss_motion_vector_resources();
    xrfg::configure_dlss_motion_vector_tracking(true);
    xrfg::configure_luke_color_origin_extent(512,32);
    auto color=create_single_slice_texture(fixture,512,32);
    auto motion=create_source_texture(fixture),depth=create_source_texture(fixture);
    struct FrozenOrigin {
        std::shared_ptr<const xrfg::DlssMotionVectorFrame> frame;
        ComPtr<ID3D12Resource> color;
    };
    const auto publish=[&](std::uint64_t stream,unsigned n,unsigned seed,bool reset=false,bool submit_receipt=true) {
        upload_pattern(fixture,motion.Get(),make_pattern(static_cast<std::uint8_t>(seed+n)));
        upload_pattern(fixture,depth.Get(),make_pattern(static_cast<std::uint8_t>(seed+n+50)));
        FrozenOrigin recorded{};recorded.color=create_single_slice_texture(fixture,512,32);
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
            xrfg::DlssMotionVectorPublication p;
            p.stream=stream;p.output=color.Get();p.motion_vectors=motion.Get();p.depth=depth.Get();
            p.producer_queue=fixture.queue();p.producer_command_list=list;
            p.output_width=512;p.output_height=32;
            p.motion_width=p.depth_width=kWidth;p.motion_height=p.depth_height=kHeight;
            p.resource_state=p.depth_resource_state=D3D12_RESOURCE_STATE_RENDER_TARGET;
            p.protect_snapshot_lifetime=true;p.reset=reset;
            p.camera_frame_token_valid=p.camera_data_valid=p.camera_matrices_valid=true;
            p.camera_frame_token=n*7;p.native_production_sequence=n;
            recorded.frame=xrfg::publish_dlss_motion_vectors(p);
            require(recorded.frame!=nullptr,"multi-handle owned native publication failed");
            require_hresult(xrfg::mark_luke_color_origin(list,color.Get(),recorded.frame->color_origin_token,
                D3D12_RESOURCE_STATE_RENDER_TARGET,fixture.device()),"multi-handle production color marker");
            const D3D12_RESOURCE_BARRIER before[]{
                transition_barrier(color.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COPY_SOURCE),
                transition_barrier(recorded.color.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COPY_DEST)};
            list->ResourceBarrier(2,before);list->CopyResource(recorded.color.Get(),color.Get());
            const D3D12_RESOURCE_BARRIER after[]{
                transition_barrier(color.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_RENDER_TARGET),
                transition_barrier(recorded.color.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_RENDER_TARGET)};
            list->ResourceBarrier(2,after);
        },submit_receipt);
        return recorded;
    };
    const auto read=[&](const FrozenOrigin& source) {
        std::uint32_t token{};
        require_hresult(xrfg::read_luke_color_origin(fixture.queue(),source.color.Get(),&token,
            D3D12_RESOURCE_STATE_RENDER_TARGET,5000),"multi-handle frozen color CRC read");
        require(token==source.frame->color_origin_token,"multi-handle frozen color lost its exact origin");
        return token;
    };
    auto a1=publish(90499,1,10);
    // The exact A2/A3 originals execute now, but their ownership receipt is
    // deliberately withheld for the cross-queue negative/positive pair below.
    auto a2=publish(90499,2,10,false,false),a3=publish(90499,3,10,false,false);
    const auto a_token=read(a3);
    require(xrfg::resolve_luke_guide_token(a_token,fixture.queue(),fixture.device())!=nullptr,
        "single-handle baseline did not resolve exact color");
    auto b1=publish(90500,1,90);
    // A second legitimate native handle has no opposite history yet. It must
    // neither borrow A's camera nor veto A's independently complete history.
    require(!xrfg::resolve_luke_guide_token(read(b1),fixture.queue(),fixture.device()),
        "new native handle borrowed another stream's opposite camera");
    auto old_a=xrfg::resolve_luke_guide_token(a_token,fixture.queue(),fixture.device());
    require(old_a && old_a->stream==90499 && old_a->publication==a3.frame->publication &&
        old_a->previous_opposite_guide->publication==a2.frame->publication &&
        old_a->previous_same_native_camera && old_a->previous_same_native_camera->publication==a1.frame->publication,
        "unrelated native handle invalidated exact retained color owner");
    auto b2=publish(90500,2,90),b3=publish(90500,3,90);
    auto current_b=xrfg::resolve_luke_guide_token(read(b3),fixture.queue(),fixture.device());
    require(current_b && current_b->stream==90500 && current_b->publication==b3.frame->publication &&
        current_b->previous_opposite_guide->publication==b2.frame->publication &&
        current_b->previous_same_native_camera && current_b->previous_same_native_camera->publication==b1.frame->publication,
        "current color did not retain its own native handle's N-1/N-2 history");
    old_a=xrfg::resolve_luke_guide_token(read(a3),fixture.queue(),fixture.device());
    require(old_a && old_a->publication==a3.frame->publication &&
        old_a->native_production_sequence==3 && current_b->native_production_sequence==3,
        "older native color borrowed newer stream identity");
    require_readback_matches(fixture,old_a->motion_vectors.Get(),make_pattern(13),"multi-handle old exact MV",old_a->resource_state);
    require_readback_matches(fixture,old_a->depth.Get(),make_pattern(63),"multi-handle old exact depth",old_a->depth_resource_state);
    require_readback_matches(fixture,current_b->motion_vectors.Get(),make_pattern(93),"multi-handle current exact MV",current_b->resource_state);
    require_readback_matches(fixture,current_b->previous_opposite_guide->motion_vectors.Get(),make_pattern(92),
        "multi-handle exact own N-1 MV",current_b->previous_opposite_guide->resource_state);

    ComPtr<ReportedDeviceAlias> wrong_owner;wrong_owner.Attach(new ReportedDeviceAlias(fixture.device()));
    require(!xrfg::resolve_luke_guide_token(a_token,fixture.queue(),wrong_owner.Get()),
        "multi-handle token bypassed exact canonical device identity");
    D3D12_COMMAND_QUEUE_DESC description{};description.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> consumer;require_hresult(fixture.device()->CreateCommandQueue(&description,
        IID_PPV_ARGS(&consumer)),"multi-handle separate consumer queue");
    require(!xrfg::resolve_luke_guide_token(a_token,consumer.Get(),fixture.device()),
        "multi-handle token bypassed native submission receipt");
    ID3D12CommandList* submitted[]{a2.frame->producer_command_list.Get(),a3.frame->producer_command_list.Get()};
    xrfg::report_dlss_motion_vector_submission(fixture.queue(),2,submitted);
    auto cross_queue=xrfg::resolve_luke_guide_token(a_token,consumer.Get(),fixture.device());
    require(cross_queue && cross_queue->producer_fence_value && cross_queue->previous_opposite_guide->producer_fence_value &&
        cross_queue->publication==a3.frame->publication,"multi-handle crossqueue did not preserve exact native fence ownership");
    require(!xrfg::resolve_luke_guide_token(0,fixture.queue(),fixture.device()) &&
        !xrfg::resolve_luke_guide_token(UINT32_MAX,fixture.queue(),fixture.device()),
        "multi-handle unknown color fell back to an arbitrary stream head");
    // Deliberately corrupt this fixture's registry claim: a process-unique
    // token cannot have two native owners. Preserve the actual GPU colors and
    // restore the fixture immediately after exercising the fail-closed guard.
    // Submission stamps an immutable registry copy. Corrupt that ACTUAL owner
    // temporarily, not the earlier CPU publication object returned by publish.
    const auto native_owner=xrfg::resolve_dlss_guide_publication(90500,b3.frame->publication,fixture.queue());
    require(native_owner && native_owner->color_origin_token==b3.frame->color_origin_token,
        "duplicate-origin counterfactual did not identify the actual submitted registry owner");
    auto forged_owner=std::const_pointer_cast<xrfg::DlssMotionVectorFrame>(native_owner);
    const auto b_token=forged_owner->color_origin_token;
    forged_owner->color_origin_token=a_token;
    require(!xrfg::resolve_luke_guide_token(read(a3),fixture.queue(),fixture.device()),
        "duplicate color-origin owners were resolved by stream iteration order");
    forged_owner->color_origin_token=b_token;forged_owner.reset();
    require(xrfg::resolve_luke_guide_token(read(b3),fixture.queue(),fixture.device())!=nullptr,
        "restored exact native origin could not resolve after ambiguity rejection");
    auto a4=publish(90499,4,10);
    require(!xrfg::resolve_luke_guide_token(read(a4),fixture.queue(),fixture.device()),
        "multi-handle join crossed a nonconsecutive native publication interval");

    // The barcode still decodes after its owner's epoch reset or retirement;
    // its now-invalid immutable identity must never attach to another owner.
    xrfg::invalidate_dlss_motion_vector_stream_history(90500);
    require(!xrfg::resolve_luke_guide_token(read(b3),fixture.queue(),fixture.device()) &&
        xrfg::resolve_luke_guide_token(read(a3),fixture.queue(),fixture.device())!=nullptr,
        "native failure reset leaked ownership across independent streams");
    xrfg::retire_dlss_motion_vector_stream(90500);
    require(!xrfg::resolve_luke_guide_token(read(b3),fixture.queue(),fixture.device()),
        "retired native handle's color remained resolvable");
    old_a.reset();cross_queue.reset();a1.frame.reset();a2.frame.reset();a4.frame.reset();
    for(unsigned n=5;n<=24;++n)static_cast<void>(publish(90499,n,10));
    require(!xrfg::resolve_luke_guide_token(read(a3),fixture.queue(),fixture.device()),
        "evicted native color fell back to a newer retained guide");
    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::retire_disabled_dlss_motion_vector_resources();
    xrfg::configure_luke_color_origin_extent(0,0);
    std::cout<<"Multi-handle native color: actual CRC transport, exact own N-1/N-2, old/current pixels, crossqueue/device/interval/reset/retirement/eviction guards PASS\n";
}

void test_gta_origin_continuity(D3D12WarpFixture& fixture) {
    xrfg::configure_dlss_motion_vector_tracking(false);xrfg::retire_disabled_dlss_motion_vector_resources();
    xrfg::configure_dlss_motion_vector_tracking(true);
    auto color=create_source_texture(fixture),motion=create_source_texture(fixture),depth=create_source_texture(fixture);
    xrfg::LukeOriginContinuity continuity;unsigned continued=0;
    std::vector<std::shared_ptr<const xrfg::DlssMotionVectorFrame>> pins;
    for(unsigned n=1;n<=12;++n) {
        upload_pattern(fixture,motion.Get(),make_pattern(static_cast<std::uint8_t>(n*3)));
        upload_pattern(fixture,depth.Get(),make_pattern(static_cast<std::uint8_t>(n*5)));
        std::shared_ptr<const xrfg::DlssMotionVectorFrame> frame;
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list){xrfg::DlssMotionVectorPublication p;
            p.stream=91500;p.output=color.Get();p.motion_vectors=motion.Get();p.depth=depth.Get();
            p.producer_queue=fixture.queue();p.producer_command_list=list;p.protect_snapshot_lifetime=true;p.raw_motion_native_span=1;
            p.output_width=p.motion_width=p.depth_width=kWidth;p.output_height=p.motion_height=p.depth_height=kHeight;
            p.resource_state=p.depth_resource_state=D3D12_RESOURCE_STATE_RENDER_TARGET;
            p.camera_frame_token_valid=p.camera_data_valid=p.camera_matrices_valid=true;p.camera_frame_token=1000+n;
            p.camera_right={1,0,0};p.camera_up={0,1,0};p.camera_forward={0,0,-1};p.camera_position={float(n)*.2F,0,0};
            p.camera_view_to_clip[0]=p.camera_view_to_clip[5]=1;p.camera_view_to_clip[11]=-1;p.camera_view_to_clip[14]=.1F;
            p.camera_clip_to_view[0]=p.camera_clip_to_view[5]=1;p.camera_clip_to_view[11]=10;p.camera_clip_to_view[14]=-1;
            p.frame_time_delta_ms=16;p.reset=n==8;frame=xrfg::publish_dlss_motion_vectors(p);});
        require(frame!=nullptr,"continuity original native publication missing");pins.push_back(frame);
        if(n<3)continue;
        const unsigned step=n-3;xrfg::LukeOriginSequenceFrame stamp;stamp.stream=frame->stream;stamp.epoch=frame->epoch;
        stamp.publication=frame->publication;stamp.native=frame->camera_frame_token;stamp.token=frame->color_origin_token;
        stamp.eye=step&1;stamp.owner=99;stamp.contexts={10,20};stamp.captures={50+step/2,50+(step+1)/2};stamp.shape={kWidth,kHeight,kWidth,kHeight};
        if(n<=4){require(xrfg::resolve_luke_guide_token(stamp.token,fixture.queue(),fixture.device())!=nullptr,"CRC anchor did not resolve its own native history");continuity.confirm(stamp,true,n*11);continue;}
        const auto prediction=continuity.predict(n*11,stamp.eye,stamp.captures,stamp.contexts);
        require(prediction&&xrfg::LukeOriginContinuity::matches(prediction->frame,stamp),"continued key differs from original produced key");
        const auto guide=xrfg::resolve_luke_guide_token(prediction->frame.token,fixture.queue(),fixture.device());
        if(n==8){require(!guide,"continuity crossed a reset into old camera/vector history");continue;}
        require(guide&&guide->publication==stamp.publication&&guide->camera_frame_token==stamp.native&&guide->previous_opposite_guide&&
            guide->previous_opposite_guide->epoch==guide->epoch&&guide->previous_opposite_guide->publication+1==guide->publication,
            "continued token did not resolve exact fresh native guides");
        require_readback_matches(fixture,guide->motion_vectors.Get(),make_pattern(static_cast<std::uint8_t>(n*3)),"continued native MV is fresh",guide->resource_state);
        require_readback_matches(fixture,guide->previous_opposite_guide->depth.Get(),make_pattern(static_cast<std::uint8_t>((n-1)*5)),"continued opposite depth is exact",guide->previous_opposite_guide->depth_resource_state);
        continuity.used();++continued;
        if(n==12)require(!continuity.confirm(stamp,true,n*11),"matching CRC recovery reset exact continued GPU history");
    }
    require(continued==7,"continuity GPU fixture did not cover the expected new native frames");
    require(!xrfg::resolve_luke_guide_token(UINT32_MAX,fixture.queue(),fixture.device()),"unknown sequence key fell back to latest guide");
    xrfg::configure_dlss_motion_vector_tracking(false);pins.clear();xrfg::retire_disabled_dlss_motion_vector_resources();
    std::cout<<"GTA continuation GPU: actual new MV/depth/fence keys, reset refusal, own-epoch recovery and matching CRC return PASS\n";
}

void test_luke_interleaved_origins(D3D12WarpFixture& fixture, unsigned native_span=1, bool reset_transition=false,bool shared_source_clock=false) {
    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::retire_disabled_dlss_motion_vector_resources();
    xrfg::configure_dlss_motion_vector_tracking(true);
    auto color=create_source_texture(fixture),motion=create_source_texture(fixture),depth=create_source_texture(fixture);
    std::vector<std::shared_ptr<const xrfg::DlssMotionVectorFrame>> produced;
    const auto publish=[&](unsigned n, unsigned token=0, bool reset=false) {
        upload_pattern(fixture,motion.Get(),make_pattern(static_cast<std::uint8_t>(n*3)));
        upload_pattern(fixture,depth.Get(),make_pattern(static_cast<std::uint8_t>(n*5)));
        std::shared_ptr<const xrfg::DlssMotionVectorFrame> frame;
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
            xrfg::DlssMotionVectorPublication p;
            p.raw_motion_native_span=native_span;
            p.stream=91000+(n&1);p.output=color.Get();p.motion_vectors=motion.Get();p.depth=depth.Get();
            p.producer_queue=fixture.queue();p.producer_command_list=list;
            p.output_width=p.motion_width=p.depth_width=kWidth;
            p.output_height=p.motion_height=p.depth_height=kHeight;
            p.resource_state=p.depth_resource_state=D3D12_RESOURCE_STATE_RENDER_TARGET;
            p.protect_snapshot_lifetime=true;p.reset=reset;
            p.camera_frame_token_valid=p.camera_data_valid=p.camera_matrices_valid=true;
            p.camera_frame_token=token?token:n+100;
            if(shared_source_clock) {
                p.source_clock_owner=0x52524432;p.source_clock_sequence=p.camera_frame_token;
                p.native_production_sequence=n/2+((n&1)?29:7);
            }
            p.camera_right={1,0,0};p.camera_up={0,1,0};p.camera_forward={0,0,-1};
            p.camera_position={n*.2F+((n&1)?-.5F:.5F)*6.4F,0,0};
            p.camera_view_to_clip[0]=p.camera_view_to_clip[5]=1;p.camera_view_to_clip[11]=-1;p.camera_view_to_clip[14]=.1F;
            p.camera_clip_to_view[0]=p.camera_clip_to_view[5]=1;p.camera_clip_to_view[11]=10;p.camera_clip_to_view[14]=-1;
            p.frame_time_delta_ms=16;
            frame=xrfg::publish_dlss_motion_vectors(p);
        });
        require(frame!=nullptr,"interleaved publication");
        return frame;
    };
    for(unsigned n=1;n<=24;++n) {
        auto frame=publish(n);produced.push_back(frame);
        if(n<4)continue;
        const auto joined=xrfg::resolve_luke_guide_token(frame->color_origin_token,fixture.queue(),fixture.device());
        require(joined && joined->luke_interleaved_history && joined->stream==frame->stream &&
            joined->serial==frame->serial && joined->previous_opposite_guide && joined->previous_same_guide &&
            joined->previous_opposite_guide->stream!=joined->stream &&
            joined->previous_same_guide->stream==joined->stream &&
            joined->previous_opposite_guide->camera_frame_token==n+99 &&
            joined->previous_same_native_camera && joined->previous_same_native_camera->token==n+98 &&
            joined->previous_serial==joined->previous_same_guide->serial,
            "interleaved exact A/B/A camera history was rejected or relabelled");
        if (shared_source_clock) {
            const auto metadata = xrfg::resolve_luke_guide_render(frame->stream, frame->epoch,
                frame->source_clock_owner, frame->source_clock_sequence, fixture.queue(), fixture.device());
            require(metadata && metadata->publication == joined->publication &&
                metadata->color_origin_token == joined->color_origin_token &&
                metadata->previous_opposite_guide == joined->previous_opposite_guide,
                "native render lookup did not return the CRC-bound GPU publication");
            require(!xrfg::resolve_luke_guide_render(frame->stream, frame->epoch + 1,
                    frame->source_clock_owner, frame->source_clock_sequence, fixture.queue(), fixture.device()) &&
                !xrfg::resolve_luke_guide_render(frame->stream, frame->epoch,
                    frame->source_clock_owner + 1, frame->source_clock_sequence, fixture.queue(), fixture.device()) &&
                !xrfg::resolve_luke_guide_render(frame->stream, frame->epoch,
                    frame->source_clock_owner, frame->source_clock_sequence + 1, fixture.queue(), fixture.device()),
                "metadata guessed across epoch, owner or eye stream");
            if (n == 6) {
                const auto& older = produced[n - 3];
                const auto retained = xrfg::resolve_luke_guide_render(older->stream, older->epoch,
                    older->source_clock_owner, older->source_clock_sequence, fixture.queue(), fixture.device());
                require(retained && retained->publication == older->publication &&
                    retained->publication != frame->publication, "older eye was relabelled as the latest production");
                const xrfg::EyeGuideKey key{9, frame->source_clock_owner, frame->stream, frame->epoch, 1};
                xrfg::EyeGuideBinding binding;
                binding.observe(key, older->source_clock_sequence, older->source_clock_sequence);
                binding.observe(key, older->source_clock_sequence, older->source_clock_sequence);
                require(!binding.accepts(1, 9), "a repeated eye taught a new binding");
                binding.observe(key, frame->source_clock_sequence, frame->source_clock_sequence);
                require(binding.accepts(1, 9) && !binding.accepts(1, 10) && !binding.accepts(2, 9),
                    "two exact anchors did not bind one compositor stream and producer");
                require(binding.accepts_fresh_render(1, 9, frame->source_clock_sequence + 1) &&
                    !binding.accepts_fresh_render(1, 9, frame->source_clock_sequence) &&
                    !binding.accepts_fresh_render(1, 9, frame->source_clock_sequence + 5),
                    "confirmed source-clock binding must accept 1..4 forward steps and reject stale or jumped renders");
                binding.observe(key, frame->source_clock_sequence, frame->source_clock_sequence + 1);
                require(!binding.accepts(1, 9), "a marker disagreement retained the binding");
                const xrfg::EyeGuideKey shared_key{9, frame->source_clock_owner, frame->stream, frame->epoch, 1, true};
                xrfg::EyeGuideBinding shared_binding;
                for (std::uint64_t r = 100; r <= 106; r += 2)
                    shared_binding.observe(shared_key, r, r - 1);
                require(shared_binding.confirmed && shared_binding.last_render == 106,
                    "four advancing shared anchors did not confirm binding");
                require(shared_binding.accepts_fresh_render(1, 9, 108) &&
                    shared_binding.accepts_fresh_render(1, 9, 110) &&
                    !shared_binding.accepts_fresh_render(1, 9, 106) &&
                    !shared_binding.accepts_fresh_render(1, 9, 105) &&
                    !shared_binding.accepts_fresh_render(1, 9, 111),
                    "fresh shared render filter must accept 1..4 forward steps and reject stale or jumped renders");
                shared_binding.advance(108);
                require(shared_binding.last_render == 108 &&
                    !shared_binding.accepts_fresh_render(1, 9, 108) &&
                    shared_binding.accepts_fresh_render(1, 9, 110),
                    "advancing shared binding must retire the consumed render ID");
                const xrfg::RepeatedEyeGuide repeated{9, older->source_clock_sequence, older->stream, older->epoch,
                    2, older->color_origin_token};
                require(repeated.find(2, 9, older->source_clock_sequence) == older->color_origin_token &&
                    !repeated.find(1, 9, older->source_clock_sequence) &&
                    !repeated.find(2, 10, older->source_clock_sequence) &&
                    !repeated.find(2, 9, frame->source_clock_sequence),
                    "the repeat cache accepted a different producer, stream or render");
                require(xrfg::use_eye_metadata(7, 0, false) && xrfg::use_eye_metadata(7, 7, false) &&
                    !xrfg::use_eye_metadata(0, 7, false) && !xrfg::use_eye_metadata(7, 8, false) &&
                    !xrfg::use_eye_metadata(7, 0, true), "metadata and marker fallback priority");
            }
        }
        require_readback_matches(fixture,joined->motion_vectors.Get(),make_pattern(static_cast<std::uint8_t>(n*3)),
            "interleaved current MV",joined->resource_state);
        require_readback_matches(fixture,joined->previous_opposite_guide->depth.Get(),make_pattern(static_cast<std::uint8_t>((n-1)*5)),
            "interleaved exact N-1 depth",joined->previous_opposite_guide->depth_resource_state);
        if(n>=22)require(std::abs(joined->calibrated_game_eye_baseline-6.4F)<.0001F,
            "interleaved production calibration did not cancel camera translation");
    }
    if(reset_transition) {
        const auto token23=produced[22]->color_origin_token,token24=produced[23]->color_origin_token;
        std::shared_ptr<const xrfg::DlssMotionVectorFrame> last;
        {
        const auto old23=produced[22],old24=produced[23];
        const auto reset25=publish(25,0,true);
        require(reset25->epoch==old23->epoch+1 && reset25->serial==1,
            "GTA fixture did not reproduce one native eye reset before delayed XR consumption");
        require(xrfg::luke_native_stream_reset(old23->stream,old23->epoch,fixture.device()) &&
            !xrfg::luke_native_stream_reset(old23->stream,reset25->epoch,fixture.device()) &&
            !xrfg::luke_native_stream_reset(old23->stream,old23->epoch,nullptr),
            "reset control preflight lost its exact accepted owner/epoch");
        const auto metadata=xrfg::luke_native_origin_metadata(reset25->color_origin_token,fixture.device());
        require(metadata&&metadata->stream==reset25->stream&&metadata->epoch==reset25->epoch&&
            metadata->publication==reset25->publication&&metadata->serial==1&&
            !xrfg::luke_native_origin_metadata(0,fixture.device())&&
            !xrfg::luke_native_origin_metadata(reset25->color_origin_token,nullptr),
            "reset metadata guessed a key or admitted a foreign consumer");
        const auto delayed24=xrfg::resolve_luke_guide_token(token24,fixture.queue(),fixture.device());
        require(delayed24 && delayed24->publication==old24->publication && delayed24->previous_opposite_guide &&
            delayed24->previous_opposite_guide->publication==old23->publication && delayed24->previous_same_guide &&
            delayed24->previous_same_guide->publication==produced[21]->publication,
            "GTA native reset discarded the exact in-flight old color N-1/N-2");
        const auto delayed23=xrfg::resolve_luke_guide_token(token23,fixture.queue(),fixture.device());
        require(delayed23 && delayed23->epoch==old23->epoch && delayed23->serial==old23->serial &&
            delayed23->previous_opposite_guide->publication==produced[21]->publication,
            "GTA old color was relabelled with the newest owner epoch");
        require_readback_matches(fixture,delayed24->motion_vectors.Get(),make_pattern(72),
            "GTA reset retained exact old MV",delayed24->resource_state);
        require_readback_matches(fixture,delayed24->previous_opposite_guide->depth.Get(),make_pattern(115),
            "GTA reset retained exact old N-1 depth",delayed24->previous_opposite_guide->depth_resource_state);
        require(!xrfg::resolve_luke_guide_token(reset25->color_origin_token,fixture.queue(),fixture.device()),
            "GTA new reset epoch borrowed the old opposite history");
        const auto next26=publish(26),next27=publish(27);
        require(!xrfg::resolve_luke_guide_token(next26->color_origin_token,fixture.queue(),fixture.device()) &&
            !xrfg::resolve_luke_guide_token(next27->color_origin_token,fixture.queue(),fixture.device()),
            "GTA incomplete/reset A/B/A interval was admitted");
        last=publish(28);
        auto recovered=xrfg::resolve_luke_guide_token(last->color_origin_token,fixture.queue(),fixture.device());
        require(recovered && recovered->publication==last->publication && recovered->previous_opposite_guide &&
            recovered->previous_opposite_guide->publication==next27->publication &&
            recovered->previous_same_guide->publication==next26->publication,
            "GTA new epoch failed to recover its exact new A/B/A history");
        }
        // Release test pins; only real registry ownership may limit reuse now.
        // No unbounded history: old keys expire naturally under the same ring limit.
        produced.clear();
        for(unsigned n=29;n<=56;++n)last=publish(n);
        require(!xrfg::resolve_luke_guide_token(token24,fixture.queue(),fixture.device()) &&
            !xrfg::resolve_luke_guide_token(token23,fixture.queue(),fixture.device()),
            "GTA reset history escaped the bounded exact-color cache");
        const auto recovered=xrfg::resolve_luke_guide_token(last->color_origin_token,fixture.queue(),fixture.device());
        require(recovered!=nullptr,"GTA bounded history blocked ongoing producer slots");
        xrfg::invalidate_dlss_motion_vector_stream_history(last->stream);
        require(!xrfg::resolve_luke_guide_token(last->color_origin_token,fixture.queue(),fixture.device()),
            "GTA explicit failed-native invalidation retained a stale color");
        xrfg::configure_dlss_motion_vector_tracking(false);
        xrfg::retire_disabled_dlss_motion_vector_resources();
        std::cout<<"GTA reset: delayed exact GPU guides, old epoch identity, strict new prime, bounded eviction and explicit invalidation PASS\n";
        return;
    }
    auto bad=publish(25,999);
    require(!xrfg::resolve_luke_guide_token(bad->color_origin_token,fixture.queue(),fixture.device()),
        "interleaved token discontinuity accepted");
    const auto good_token=produced.back()->color_origin_token;
    xrfg::invalidate_dlss_motion_vector_stream_history(produced[22]->stream);
    require(!xrfg::resolve_luke_guide_token(good_token,fixture.queue(),fixture.device()),
        "interleaved retired opposite epoch remained usable");
    xrfg::configure_dlss_motion_vector_tracking(false);
    produced.clear();xrfg::retire_disabled_dlss_motion_vector_resources();
    std::cout<<"Interleaved A/B/A: original identities, exact GPU pixels, calibration, missing token and opposite epoch rejection PASS\n";
}

void test_luke_production_camera_units(D3D12WarpFixture& fixture) {
    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::retire_disabled_dlss_motion_vector_resources();
    xrfg::configure_dlss_motion_vector_tracking(true);
    auto color = create_source_texture(fixture);
    auto motion = create_source_texture(fixture);
    auto depth = create_source_texture(fixture);
    std::shared_ptr<const xrfg::DlssMotionVectorFrame> frame;
    const auto publish = [&](unsigned n, float baseline, bool reset = false) {
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
            xrfg::DlssMotionVectorPublication p;
            p.stream = 90059; p.output = color.Get(); p.motion_vectors = motion.Get();
            p.depth = depth.Get(); p.producer_queue = fixture.queue(); p.producer_command_list = list;
            p.output_width = p.motion_width = p.depth_width = kWidth;
            p.output_height = p.motion_height = p.depth_height = kHeight;
            p.resource_state = p.depth_resource_state = D3D12_RESOURCE_STATE_RENDER_TARGET;
            p.protect_snapshot_lifetime = true; p.reset = reset;
            p.camera_data_valid = true; p.camera_right = {1, 0, 0};
            p.camera_position = {n * .2F + ((n & 1) ? -.5F : .5F) * baseline, 0, 0};
            p.frame_time_delta_ms = 16;
            frame = xrfg::publish_dlss_motion_vectors(p);
        });
        require(frame != nullptr, "camera-unit protected production failed");
        return frame;
    };
    std::shared_ptr<const xrfg::DlssMotionVectorFrame> earlier;
    for (unsigned n = 1; n <= 12; ++n) {
        auto produced = publish(n, 6.4F);
        if (n < 11) require(produced->calibrated_game_eye_baseline == 0,
            "camera calibration admitted before nine independent ABA productions");
        else require(std::abs(produced->calibrated_game_eye_baseline - 6.4F) < .0001F,
            "producer calibration did not cancel linear translation");
        if (n == 9) {
            earlier = produced;
            for (unsigned query = 0; query != 12; ++query) {
                const auto joined = xrfg::resolve_luke_guide_token(
                    earlier->color_origin_token, fixture.queue(), fixture.device());
                require(joined && joined->calibrated_game_eye_baseline == 0,
                    "repeated consumers supplied false calibration confidence");
            }
        }
    }
    {
        const auto old = xrfg::resolve_luke_guide_token(
            earlier->color_origin_token, fixture.queue(), fixture.device());
        const auto newest = xrfg::resolve_luke_guide_token(
            frame->color_origin_token, fixture.queue(), fixture.device());
        require(old && old->calibrated_game_eye_baseline == 0 &&
            earlier->calibrated_game_eye_baseline == 0 && newest &&
            std::abs(newest->calibrated_game_eye_baseline - 6.4F) < .0001F,
            "old color identity borrowed newer camera calibration");
    }
    earlier.reset();
    publish(13, 12.8F, true);
    for (unsigned n = 14; n <= 24; ++n) {
        const auto produced = publish(n, 12.8F);
        if (n < 24) require(produced->calibrated_game_eye_baseline == 0,
            "producer epoch reset retained stale unit calibration");
        else require(std::abs(produced->calibrated_game_eye_baseline - 12.8F) < .0001F,
            "new producer epoch could not recalibrate its units");
    }
    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::retire_disabled_dlss_motion_vector_resources();
    std::cout << "Camera units: production-order ABA, skipped/repeated/older consumers, immutable barcode join, epoch reset PASS\n";
}

void test_stereo_capture_ring(D3D12WarpFixture& fixture) {
    std::array<ComPtr<ID3D12Resource>, 3> sources{
        create_source_texture(fixture),
        create_source_texture(fixture),
        create_source_texture(fixture),
    };
    std::array<ID3D12Resource*, 3> source_pointers{
        sources[0].Get(),
        sources[1].Get(),
        sources[2].Get(),
    };

    xrfg::D3D12SwapchainHistory history;
    require(
        operation_succeeded(history.initialize(
            fixture.device(),
            fixture.queue(),
            std::span<ID3D12Resource* const>(source_pointers.data(), source_pointers.size()),
            D3D12_RESOURCE_STATE_RENDER_TARGET)),
        "D3D12SwapchainHistory::initialize failed");
    require(history.initialized(), "history did not report initialized state");
    require(xrfg::D3D12SwapchainHistory::kSlotCount == 3, "history ring is not three slots");

    const StereoPattern pattern_a = make_pattern(11);
    const StereoPattern pattern_b = make_pattern(73);
    const StereoPattern pattern_c = make_pattern(149);

    upload_pattern(fixture, sources[2].Get(), pattern_a);
    xrfg::D3D12HistoryCaptureTicket ticket_a{};
    require(
        operation_succeeded(history.capture(2, &ticket_a)),
        "capture A failed");
    require(
        ticket_a.serial == 1 && ticket_a.slot == 0 && ticket_a.source_index == 2 &&
            ticket_a.fence_value != 0,
        "capture A ticket is incorrect");
    require(operation_succeeded(history.commit(ticket_a)), "commit A failed");
    CaptureResources capture_a = acquire_capture_for_inspection(history, ticket_a);
    fixture.wait_for_fence(capture_a.fence.Get(), ticket_a.fence_value);
    require_private_resource_shape(sources[2].Get(), capture_a.resource.Get());
    require_readback_matches(fixture, capture_a.resource.Get(), pattern_a, "capture A");
    retire_completed_inspection(fixture, history, capture_a);

    upload_pattern(fixture, sources[0].Get(), pattern_b);
    xrfg::D3D12HistoryCaptureTicket ticket_b{};
    require(
        operation_succeeded(history.capture(0, &ticket_b)),
        "capture B failed");
    require(
        ticket_b.serial == 2 && ticket_b.slot == 1 && ticket_b.source_index == 0 &&
            ticket_b.fence_value > ticket_a.fence_value,
        "capture B ticket is incorrect");
    require(operation_succeeded(history.commit(ticket_b)), "commit B failed");
    CaptureResources capture_b = acquire_capture_for_inspection(history, ticket_b);
    fixture.wait_for_fence(capture_b.fence.Get(), ticket_b.fence_value);
    require(capture_a.resource.Get() != capture_b.resource.Get(), "A and B use the same history slot");
    require_private_resource_shape(sources[0].Get(), capture_b.resource.Get());
    require_readback_matches(fixture, capture_b.resource.Get(), pattern_b, "capture B");
    retire_completed_inspection(fixture, history, capture_b);
    CaptureResources capture_a_after_b = acquire_capture_for_inspection(history, ticket_a);
    fixture.wait_for_fence(capture_a_after_b.fence.Get(), ticket_a.fence_value);
    require_readback_matches(
        fixture,
        capture_a_after_b.resource.Get(),
        pattern_a,
        "capture A after B");
    retire_completed_inspection(fixture, history, capture_a_after_b);

    const StereoPattern discarded_pattern = make_pattern(103);
    upload_pattern(fixture, sources[1].Get(), discarded_pattern);
    xrfg::D3D12HistoryCaptureTicket discarded_ticket{};
    require(
        operation_succeeded(history.capture(1, &discarded_ticket)),
        "discard candidate capture failed");
    require(
        discarded_ticket.serial == 3 && discarded_ticket.slot == 2 &&
            discarded_ticket.source_index == 1 &&
            discarded_ticket.fence_value > ticket_b.fence_value,
        "discard candidate ticket is incorrect");
    history.discard(discarded_ticket);

    xrfg::D3D12HistoryConsumerLease discarded_lease{};
    ID3D12Resource* discarded_resource = nullptr;
    ID3D12Fence* discarded_fence = nullptr;
    require(
        !operation_succeeded(history.acquire_consumer(
            discarded_ticket,
            &discarded_lease,
            &discarded_resource,
            &discarded_fence)),
        "discarded ticket remained valid");
    require(
        discarded_resource == nullptr && discarded_fence == nullptr,
        "discarded ticket returned COM objects");
    require(
        operation_succeeded(history.wait_for_idle()),
        "discarded capture did not drain");

    upload_pattern(fixture, sources[2].Get(), pattern_c);
    xrfg::D3D12HistoryCaptureTicket ticket_c{};
    require(
        operation_succeeded(history.capture(2, &ticket_c)),
        "capture C failed");
    require(
        ticket_c.serial == 3 && ticket_c.slot == 2 && ticket_c.source_index == 2 &&
            ticket_c.fence_value > discarded_ticket.fence_value,
        "capture C ticket is incorrect");
    require(
        ticket_c.serial == discarded_ticket.serial && ticket_c.slot == discarded_ticket.slot,
        "capture after discard did not reuse the same serial and slot");
    require(operation_succeeded(history.commit(ticket_c)), "commit C failed");
    CaptureResources capture_c = acquire_capture_for_inspection(history, ticket_c);
    fixture.wait_for_fence(capture_c.fence.Get(), ticket_c.fence_value);
    require(
        capture_c.resource.Get() != capture_a.resource.Get() &&
            capture_c.resource.Get() != capture_b.resource.Get(),
        "capture C did not use the independent third history slot");
    require_readback_matches(fixture, capture_c.resource.Get(), pattern_c, "capture C");
    retire_completed_inspection(fixture, history, capture_c);
    CaptureResources capture_b_after_c = acquire_capture_for_inspection(history, ticket_b);
    fixture.wait_for_fence(capture_b_after_c.fence.Get(), ticket_b.fence_value);
    require_readback_matches(
        fixture,
        capture_b_after_c.resource.Get(),
        pattern_b,
        "capture B after C");
    retire_completed_inspection(fixture, history, capture_b_after_c);
    CaptureResources capture_a_after_c = acquire_capture_for_inspection(history, ticket_a);
    fixture.wait_for_fence(capture_a_after_c.fence.Get(), ticket_a.fence_value);
    require_readback_matches(
        fixture,
        capture_a_after_c.resource.Get(),
        pattern_a,
        "capture A retained across the third slot");
    retire_completed_inspection(fixture, history, capture_a_after_c);

    const HRESULT reinitialize_result = history.initialize(
        fixture.device(),
        fixture.queue(),
        std::span<ID3D12Resource* const>(source_pointers.data(), source_pointers.size()),
        D3D12_RESOURCE_STATE_RENDER_TARGET);
    require(FAILED(reinitialize_result), "second initialize unexpectedly succeeded");
    CaptureResources capture_b_after_reinitialize =
        acquire_capture_for_inspection(history, ticket_b);
    CaptureResources capture_c_after_reinitialize =
        acquire_capture_for_inspection(history, ticket_c);
    require(
        capture_b_after_reinitialize.resource.Get() == capture_b.resource.Get() &&
            capture_c_after_reinitialize.resource.Get() == capture_c.resource.Get(),
        "failed reinitialize invalidated or replaced committed captures");
    history.cancel_consumer(capture_b_after_reinitialize.lease);
    history.cancel_consumer(capture_c_after_reinitialize.lease);

    require(operation_succeeded(history.invalidate()), "history invalidate failed");
    for (const auto& invalidated_ticket : {ticket_b, ticket_c}) {
        xrfg::D3D12HistoryConsumerLease invalidated_lease{};
        ID3D12Resource* invalidated_resource = nullptr;
        ID3D12Fence* invalidated_fence = nullptr;
        require(
            !operation_succeeded(history.acquire_consumer(
                invalidated_ticket,
                &invalidated_lease,
                &invalidated_resource,
                &invalidated_fence)),
            "invalidate left an old committed ticket resolvable");
        require(
            invalidated_resource == nullptr && invalidated_fence == nullptr,
            "invalidated ticket returned COM objects");
    }

    const StereoPattern pattern_d = make_pattern(181);
    upload_pattern(fixture, sources[1].Get(), pattern_d);
    xrfg::D3D12HistoryCaptureTicket ticket_d{};
    require(
        operation_succeeded(history.capture(1, &ticket_d)),
        "capture after invalidate failed");
    require(
        ticket_d.serial > ticket_c.serial && ticket_d.serial == 4 &&
            ticket_d.slot == 0 && ticket_d.source_index == 1 &&
            ticket_d.fence_value > ticket_c.fence_value,
        "capture after invalidate reset serial/fence identity");
    require(
        operation_succeeded(history.commit(ticket_d)),
        "capture after invalidate commit failed");
    CaptureResources capture_d = acquire_capture_for_inspection(history, ticket_d);
    fixture.wait_for_fence(capture_d.fence.Get(), ticket_d.fence_value);
    require_readback_matches(fixture, capture_d.resource.Get(), pattern_d, "capture D after invalidate");
    retire_completed_inspection(fixture, history, capture_d);

    xrfg::D3D12HistoryConsumerLease stale_lease{};
    ID3D12Resource* stale_resource = nullptr;
    ID3D12Fence* stale_fence = nullptr;
    require(
        !operation_succeeded(history.acquire_consumer(
            ticket_a,
            &stale_lease,
            &stale_resource,
            &stale_fence)),
        "overwritten capture A ticket remained valid");
    require(
        stale_resource == nullptr && stale_fence == nullptr,
        "rejected stale ticket returned COM objects");

    require_source_is_render_target(fixture, sources[1].Get());
    require(operation_succeeded(history.wait_for_idle()), "history wait_for_idle failed");
}

void test_ordered_history_reader(D3D12WarpFixture& fixture) {
    auto source=create_source_texture(fixture);
    const auto pattern=make_pattern(117);upload_pattern(fixture,source.Get(),pattern);
    ID3D12Resource* sources[]{source.Get()};
    xrfg::D3D12SwapchainHistory history;
    require_hresult(history.initialize(fixture.device(),fixture.queue(),sources,D3D12_RESOURCE_STATE_RENDER_TARGET),"ordered history init");
    xrfg::D3D12HistoryCaptureTicket ticket{};
    require_hresult(history.capture(0,&ticket),"ordered history capture");
    require_hresult(history.commit(ticket),"ordered history commit");
    auto original=acquire_capture_for_inspection(history,ticket);
    fixture.wait_for_fence(original.fence.Get(),ticket.fence_value);
    ComPtr<ID3D12Fence> gate,done;
    require_hresult(fixture.device()->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&gate)),"ordered predecessor fence");
    require_hresult(fixture.device()->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&done)),"ordered successor fence");
    // Release a deliberately blocked dependency on every exception path.
    struct ReleaseGate {ID3D12Fence* fence;~ReleaseGate(){fence->Signal(1);}} release{gate.Get()};
    require_hresult(history.retire_consumer(original.lease,gate.Get(),1),"ordered predecessor retire");
    xrfg::D3D12HistoryConsumerLease lease{};ComPtr<ID3D12Resource> image;ComPtr<ID3D12Fence> producer;
    const auto acquire=[&](ID3D12CommandQueue* queue) {
        image.Reset();producer.Reset();
        return history.acquire_consumer(ticket,&lease,&image,&producer,queue);
    };
    require(acquire(nullptr)==HRESULT_FROM_WIN32(ERROR_BUSY),"baseline nonblocking reader must refuse incomplete predecessor");
    const auto started=std::chrono::steady_clock::now();
    require_hresult(acquire(fixture.queue()),"ordered reader incorrectly rejects valid retained eye");
    require(std::chrono::steady_clock::now()-started<std::chrono::milliseconds(500),"ordered reader waited on CPU");
    xrfg::D3D12HistoryConsumerLease other{};ComPtr<ID3D12Resource> other_image;ComPtr<ID3D12Fence> other_producer;
    require(history.acquire_consumer(ticket,&other,&other_image,&other_producer,fixture.queue())==HRESULT_FROM_WIN32(ERROR_BUSY),
        "ordered read must not steal an active CPU lease");
    history.cancel_consumer(lease);
    require(acquire(nullptr)==HRESULT_FROM_WIN32(ERROR_BUSY),"cancel discarded outstanding predecessor protection");
    require_hresult(acquire(fixture.queue()),"ordered retry after cancel");
    require_hresult(fixture.queue()->Signal(done.Get(),1),"ordered successor signal");
    require_hresult(history.retire_consumer(lease,done.Get(),1),"ordered successor retirement");
    require(done->GetCompletedValue()==0,"successor passed incomplete predecessor");
    require(acquire(nullptr)==HRESULT_FROM_WIN32(ERROR_BUSY),"retirement lost successor protection");
    require_hresult(gate->Signal(1),"ordered release predecessor");
    fixture.wait_for_fence(done.Get(),1);
    auto inspected=acquire_capture_for_inspection(history,ticket);
    require_readback_matches(fixture,inspected.resource.Get(),pattern,"ordered retained eye pixels");
    retire_completed_inspection(fixture,history,inspected);
    require_hresult(history.wait_for_idle(),"ordered history drain");
}

void test_capture_is_async_and_consumer_fence_blocks_reuse(D3D12WarpFixture& fixture) {
    std::array<ComPtr<ID3D12Resource>, 3> sources{
        create_source_texture(fixture),
        create_source_texture(fixture),
        create_source_texture(fixture),
    };
    std::array<ID3D12Resource*, 3> source_pointers{
        sources[0].Get(),
        sources[1].Get(),
        sources[2].Get(),
    };
    const StereoPattern pattern = make_pattern(211);
    upload_pattern(fixture, sources[0].Get(), pattern);

    xrfg::D3D12SwapchainHistory history;
    require(
        operation_succeeded(history.initialize(
            fixture.device(),
            fixture.queue(),
            std::span<ID3D12Resource* const>(source_pointers.data(), source_pointers.size()),
            D3D12_RESOURCE_STATE_RENDER_TARGET)),
        "gate history initialization failed");

    ComPtr<ID3D12Fence> gate;
    require_hresult(
        fixture.device()->CreateFence(
            0,
            D3D12_FENCE_FLAG_NONE,
            IID_PPV_ARGS(gate.GetAddressOf())),
        "ID3D12Device::CreateFence(gate)");
    require_hresult(fixture.queue()->Wait(gate.Get(), 1), "ID3D12CommandQueue::Wait(gate)");

    struct CaptureOutcome {
        HRESULT result{E_FAIL};
        xrfg::D3D12HistoryCaptureTicket ticket{};
    };
    std::promise<void> capture_entered;
    std::future<void> entered = capture_entered.get_future();
    std::future<CaptureOutcome> capture = std::async(
        std::launch::async,
        [&history, promise = std::move(capture_entered)]() mutable {
            promise.set_value();
            CaptureOutcome outcome{};
            outcome.result = history.capture(0, &outcome.ticket);
            return outcome;
        });
    require(
        entered.wait_for(std::chrono::seconds(2)) == std::future_status::ready,
        "capture worker did not start");

    const bool returned_while_gpu_blocked =
        capture.wait_for(std::chrono::milliseconds(500)) == std::future_status::ready;
    if (!returned_while_gpu_blocked) {
        require_hresult(gate->Signal(1), "ID3D12Fence::Signal(gate cleanup)");
        fail("capture blocked the CPU on its producer fence");
    }

    const CaptureOutcome outcome = capture.get();
    require(operation_succeeded(outcome.result), "asynchronous gated capture failed");
    require(operation_succeeded(history.commit(outcome.ticket)), "gated capture commit failed");

    xrfg::D3D12HistoryConsumerLease lease{};
    ID3D12Resource* raw_resource = nullptr;
    ID3D12Fence* raw_producer_fence = nullptr;
    require(
        operation_succeeded(history.acquire_consumer(
            outcome.ticket,
            &lease,
            &raw_resource,
            &raw_producer_fence)),
        "failed to acquire the asynchronous history consumer");
    ComPtr<ID3D12Resource> leased_resource;
    ComPtr<ID3D12Fence> producer_fence;
    leased_resource.Attach(raw_resource);
    producer_fence.Attach(raw_producer_fence);
    require(
        producer_fence->GetCompletedValue() < outcome.ticket.fence_value,
        "capture producer fence completed before the gated assertion");

    ComPtr<ID3D12Fence> consumer_completion;
    require_hresult(
        fixture.device()->CreateFence(
            0,
            D3D12_FENCE_FLAG_NONE,
            IID_PPV_ARGS(consumer_completion.GetAddressOf())),
        "ID3D12Device::CreateFence(consumer completion)");
    require(
        operation_succeeded(history.retire_consumer(lease, consumer_completion.Get(), 1)),
        "consumer lease retirement failed");

    xrfg::D3D12HistoryCaptureTicket ticket_b{};
    require(
        operation_succeeded(history.capture(1, &ticket_b)) &&
            operation_succeeded(history.commit(ticket_b)),
        "the independent second ring slot did not accept an asynchronous capture");

    xrfg::D3D12HistoryCaptureTicket ticket_c{};
    require(
        operation_succeeded(history.capture(2, &ticket_c)) &&
            operation_succeeded(history.commit(ticket_c)),
        "the independent third ring slot did not accept an asynchronous capture");
    require(
        ticket_c.serial == 3 && ticket_c.slot == 2,
        "third asynchronous capture did not preserve rolling chronology");

    xrfg::D3D12HistoryCaptureTicket blocked_ticket{};
    require(
        history.capture(0, &blocked_ticket) == HRESULT_FROM_WIN32(ERROR_BUSY) &&
            blocked_ticket.serial == 0,
        "history overwrote a slot protected by an incomplete consumer fence");

    require_hresult(gate->Signal(1), "ID3D12Fence::Signal(gate)");
    fixture.wait_for_fence(producer_fence.Get(), ticket_c.fence_value);
    require(
        history.capture(0, &blocked_ticket) == HRESULT_FROM_WIN32(ERROR_BUSY),
        "producer completion bypassed the independent consumer fence");

    require_hresult(
        consumer_completion->Signal(1),
        "ID3D12Fence::Signal(consumer completion)");
    xrfg::D3D12HistoryCaptureTicket ticket_d{};
    require(
        operation_succeeded(history.capture(0, &ticket_d)) &&
            operation_succeeded(history.commit(ticket_d)),
        "history slot did not become reusable after consumer completion");
    require(
        ticket_d.slot == outcome.ticket.slot && ticket_d.serial == 4,
        "history did not preserve chronological ring identity after lease retirement");
    require(operation_succeeded(history.wait_for_idle()), "asynchronous history drain failed");
    require_source_is_render_target(fixture, sources[0].Get());
}

void test_depth_capture_path(D3D12WarpFixture& fixture) {
    std::array<ComPtr<ID3D12Resource>, 2> sources{
        create_depth_source_texture(fixture),
        create_depth_source_texture(fixture),
    };
    std::array<ID3D12Resource*, 2> source_pointers{
        sources[0].Get(),
        sources[1].Get(),
    };
    constexpr std::array<float, kEyeCount> kCapturedDepths{0.25F, 0.75F};
    clear_depth_slices(fixture, sources[1].Get(), kCapturedDepths);

    xrfg::D3D12SwapchainHistory history;
    require(
        operation_succeeded(history.initialize(
            fixture.device(),
            fixture.queue(),
            std::span<ID3D12Resource* const>(source_pointers.data(), source_pointers.size()),
            D3D12_RESOURCE_STATE_DEPTH_WRITE)),
        "depth history initialization failed");

    xrfg::D3D12HistoryCaptureTicket ticket{};
    require(
        operation_succeeded(history.capture(1, &ticket)),
        "depth capture failed");
    require(
        ticket.serial == 1 && ticket.slot == 0 && ticket.source_index == 1 &&
            ticket.fence_value != 0,
        "depth capture ticket is incorrect");
    require(operation_succeeded(history.commit(ticket)), "depth capture commit failed");

    CaptureResources capture = acquire_capture_for_inspection(history, ticket);
    fixture.wait_for_fence(capture.fence.Get(), ticket.fence_value);
    require_private_resource_shape(sources[1].Get(), capture.resource.Get());
    require_depth_readback_matches(fixture, capture.resource.Get(), kCapturedDepths);
    retire_completed_inspection(fixture, history, capture);

    // No transition is recorded here: the debug layer validates that capture restored
    // the OpenXR-required DEPTH_WRITE state before returning.
    constexpr std::array<float, kEyeCount> kPostCaptureDepths{0.5F, 0.625F};
    clear_depth_slices(fixture, sources[1].Get(), kPostCaptureDepths);
    require(
        operation_succeeded(history.wait_for_idle()),
        "depth history wait_for_idle failed");
}

void test_depth_private_history_allows_shader_resource_views(D3D12WarpFixture& fixture) {
    ComPtr<ID3D12Resource> source = create_depth_source_texture(
        fixture,
        D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE);
    std::array<ID3D12Resource*, 1> source_pointers{source.Get()};
    require(
        (source->GetDesc().Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) != 0,
        "DENY_SHADER_RESOURCE source fixture is missing its flag");

    constexpr std::array<float, kEyeCount> kDepths{0.375F, 0.875F};
    clear_depth_slices(fixture, source.Get(), kDepths);
    xrfg::D3D12SwapchainHistory history;
    require(
        operation_succeeded(history.initialize(
            fixture.device(),
            fixture.queue(),
            std::span<ID3D12Resource* const>(source_pointers.data(), source_pointers.size()),
            D3D12_RESOURCE_STATE_DEPTH_WRITE)),
        "DENY_SHADER_RESOURCE history initialization failed");

    xrfg::D3D12HistoryCaptureTicket ticket{};
    require(
        operation_succeeded(history.capture(0, &ticket)),
        "DENY_SHADER_RESOURCE capture failed");
    require(
        operation_succeeded(history.commit(ticket)),
        "DENY_SHADER_RESOURCE capture commit failed");
    CaptureResources capture = acquire_capture_for_inspection(history, ticket);
    fixture.wait_for_fence(capture.fence.Get(), ticket.fence_value);
    require(
        (capture.resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) == 0,
        "private history retained DENY_SHADER_RESOURCE");
    require(
        (capture.resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0,
        "private history lost depth-stencil compatibility");
    require_depth_readback_matches(fixture, capture.resource.Get(), kDepths);
    retire_completed_inspection(fixture, history, capture);
    constexpr std::array<float, kEyeCount> kPostCaptureDepths{0.125F, 0.625F};
    clear_depth_slices(fixture, source.Get(), kPostCaptureDepths);
    require(
        operation_succeeded(history.wait_for_idle()),
        "shader-readable history wait_for_idle failed");
}

void test_copy_only_afw_transport(D3D12WarpFixture& fixture,
    xrfg::D3D12OpticalFlowBackend backend=xrfg::D3D12OpticalFlowBackend::fidelity_fx, bool deferred=false) {
    std::array<ComPtr<ID3D12Resource>,3> sources{
        create_source_texture(fixture), create_source_texture(fixture), create_source_texture(fixture)};
    std::array<ComPtr<ID3D12Resource>,3> destinations{
        create_source_texture(fixture), create_source_texture(fixture), create_source_texture(fixture)};
    std::array<ComPtr<ID3D12Resource>,3> synthetic{
        create_source_texture(fixture), create_source_texture(fixture), create_source_texture(fixture)};
    std::array<ID3D12Resource*,3> source_ptrs{sources[0].Get(),sources[1].Get(),sources[2].Get()};
    std::array<ID3D12Resource*,3> destination_ptrs{destinations[0].Get(),destinations[1].Get(),destinations[2].Get()};
    std::array<ID3D12Resource*,3> synthetic_ptrs{synthetic[0].Get(),synthetic[1].Get(),synthetic[2].Get()};
    const auto pattern_a=make_pattern(17), pattern_b=make_pattern(71), pattern_c=make_pattern(119);
    const auto sentinel=make_pattern(203);
    upload_pattern(fixture,sources[0].Get(),pattern_a);
    upload_pattern(fixture,sources[1].Get(),pattern_b);
    upload_pattern(fixture,sources[2].Get(),pattern_c);
    for(UINT i=0;i<3;++i) {
        upload_pattern(fixture,destinations[i].Get(),sentinel);
        upload_pattern(fixture,synthetic[i].Get(),sentinel);
    }
    auto history=std::make_shared<xrfg::D3D12SwapchainHistory>();
    require_hresult(history->initialize(fixture.device(),fixture.queue(),source_ptrs,
        D3D12_RESOURCE_STATE_RENDER_TARGET),"copy-only history initialize");
    xrfg::D3D12FrameSynthesizer synthesizer;
    // FidelityFX is deliberately selected: AFW transport must not dispatch its
    // generic prime packing/warmups, nor change any synthetic output pixels.
    require_hresult(synthesizer.initialize(fixture.device(),fixture.queue(),history,
        destination_ptrs,synthetic_ptrs,kFormat,D3D12_RESOURCE_STATE_RENDER_TARGET,
        backend,{},false,xrfg::D3D12FrameGenerationMode::ofxr,false,deferred),"copy-only synthesizer initialize");
    const auto views=make_reprojection_views();
    xrfg::D3D12HistoryCaptureTicket capture_a{},capture_b{},capture_c{};
    require_hresult(history->capture(0,&capture_a),"copy-only capture A");
    require_hresult(history->commit(capture_a),"copy-only commit A");
    xrfg::D3D12FrameSynthesisTicket invalid{};
    require(FAILED(synthesizer.submit_copy(capture_a,
        std::span<const xrfg::D3D12ReprojectionView>(views.data(),1),0,&invalid)) &&
        invalid.current_serial==0 && invalid.fence_value==0,
        "copy-only accepted incomplete view metadata or consumed a ticket");
    require(FAILED(synthesizer.submit_copy(capture_a,views,3,&invalid)) &&
        invalid.current_serial==0 && invalid.fence_value==0,
        "copy-only accepted an invalid destination index");

    ComPtr<ID3D12Fence> gate;
    require_hresult(fixture.device()->CreateFence(0,D3D12_FENCE_FLAG_NONE,
        IID_PPV_ARGS(gate.GetAddressOf())),"copy-only gate create");
    require_hresult(fixture.queue()->Wait(gate.Get(),1),"copy-only blocked queue");
    struct CopyOutcome { HRESULT result{E_FAIL}; xrfg::D3D12FrameSynthesisTicket ticket{}; };
    auto future=std::async(std::launch::async,[&] {
        CopyOutcome outcome;
        outcome.result=synthesizer.submit_copy(capture_a,views,2,&outcome.ticket);
        return outcome;
    });
    if(future.wait_for(std::chrono::milliseconds(500))!=std::future_status::ready) {
        require_hresult(gate->Signal(1),"copy-only timeout cleanup");
        (void)future.get();
        fail("copy-only submit waited on GPU completion");
    }
    const auto copied_a=future.get();
    // Observe everything while the queue is blocked, then release before any
    // assertion can unwind GPU-owned resources with an unsignaled test gate.
    const HRESULT pending_copy=synthesizer.wait_for_previous_submission(0);
    xrfg::D3D12HistoryConsumerLease blocked_lease{};
    ID3D12Resource* blocked_resource=nullptr;ID3D12Fence* blocked_fence=nullptr;
    const HRESULT pending_history=history->acquire_consumer(capture_a,&blocked_lease,
        &blocked_resource,&blocked_fence);
    if(SUCCEEDED(pending_history)) {
        history->cancel_consumer(blocked_lease);
        if(blocked_resource)blocked_resource->Release();
        if(blocked_fence)blocked_fence->Release();
    }
    const HRESULT capture_b_result=history->capture(1,&capture_b);
    const HRESULT commit_b_result=SUCCEEDED(capture_b_result)?history->commit(capture_b):capture_b_result;
    const HRESULT capture_c_result=history->capture(2,&capture_c);
    const HRESULT commit_c_result=SUCCEEDED(capture_c_result)?history->commit(capture_c):capture_c_result;
    xrfg::D3D12HistoryCaptureTicket blocked_capture{};
    const HRESULT pending_reuse=history->capture(0,&blocked_capture);
    require_hresult(gate->Signal(1),"copy-only release queue gate");
    require_hresult(copied_a.result,"copy-only asynchronous submit A");
    require(copied_a.ticket.previous_serial==0 && copied_a.ticket.current_serial==capture_a.serial &&
        copied_a.ticket.fence_value!=0 && copied_a.ticket.synthetic_fence_value==copied_a.ticket.fence_value &&
        copied_a.ticket.current_destination_index==2 &&
        copied_a.ticket.synthetic_destination_index==std::numeric_limits<std::uint32_t>::max(),
        "copy-only submission did not preserve exact ticket/fence/destination identity");
    require(FAILED(pending_copy),"copy-only completion fence passed the blocked queue");
    require(pending_history==HRESULT_FROM_WIN32(ERROR_BUSY),
        "copy-only retired its history lease without protecting pending GPU access");
    require_hresult(capture_b_result,"copy-only concurrent capture B");
    require_hresult(commit_b_result,"copy-only concurrent commit B");
    require_hresult(capture_c_result,"copy-only concurrent capture C");
    require_hresult(commit_c_result,"copy-only concurrent commit C");
    require(pending_reuse==HRESULT_FROM_WIN32(ERROR_BUSY) && blocked_capture.serial==0,
        "copy-only pending consumer allowed ring-slot overwrite");
    require_frame_start_gate(synthesizer,"copy-only completion A");
    require_readback_matches(fixture,destinations[2].Get(),pattern_a,
        "copy-only exact A",D3D12_RESOURCE_STATE_RENDER_TARGET);
    for(UINT i=0;i<3;++i)require_readback_matches(fixture,synthetic[i].Get(),sentinel,
        "copy-only synthetic untouched",D3D12_RESOURCE_STATE_RENDER_TARGET);
    // Completion, not a retained temporal anchor, owns this copy lease.
    CaptureResources inspected_a=acquire_capture_for_inspection(*history,capture_a);
    require_readback_matches(fixture,inspected_a.resource.Get(),pattern_a,"copy-only retained history A");
    retire_completed_inspection(fixture,*history,inspected_a);
    xrfg::D3D12FrameSynthesisTicket implicit_pair{};
    require(FAILED(synthesizer.submit_pair(capture_b,views,views,0,1,&implicit_pair)) &&
        implicit_pair.current_serial==0 && implicit_pair.fence_value==0,
        "copy-only transport secretly primed a temporal synthesis anchor");

    xrfg::D3D12FrameSynthesisTicket copied_b{};
    require_hresult(synthesizer.submit_copy(capture_b,views,1,&copied_b),"copy-only submit B");
    require(copied_b.previous_serial==0 && copied_b.current_serial==capture_b.serial &&
        copied_b.fence_value>copied_a.ticket.fence_value,
        "copy-only B did not advance its independent completion fence");
    require_frame_start_gate(synthesizer,"copy-only completion B");
    require_readback_matches(fixture,destinations[1].Get(),pattern_b,
        "copy-only exact B",D3D12_RESOURCE_STATE_RENDER_TARGET);
    require_readback_matches(fixture,destinations[2].Get(),pattern_a,
        "copy-only previous destination unchanged",D3D12_RESOURCE_STATE_RENDER_TARGET);
    for(UINT i=0;i<3;++i)require_readback_matches(fixture,synthetic[i].Get(),sentinel,
        "copy-only second synthetic untouched",D3D12_RESOURCE_STATE_RENDER_TARGET);
    require_source_is_render_target(fixture,sources[0].Get());
    require_source_is_render_target(fixture,sources[1].Get());

    // Returning to genuine OFXR must explicitly execute its original prime;
    // AFW transport neither substitutes it nor leaves a false warm anchor.
    if(deferred && backend==xrfg::D3D12OpticalFlowBackend::nvidia) {
        // WARP can copy, but cannot initialize hardware OFA. Its failure must
        // return without draining unrelated work blocked on a future gate.
        require_hresult(fixture.queue()->Wait(gate.Get(),2),"unavailable OFA gate");
        auto unavailable=std::async(std::launch::async,[&] {
            xrfg::D3D12FrameSynthesisTicket rejected{};
            return synthesizer.submit_prime(capture_c,views,0,&rejected);
        });
        const bool returned=unavailable.wait_for(std::chrono::milliseconds(500))==std::future_status::ready;
        require_hresult(gate->Signal(2),"unavailable OFA cleanup gate");
        const auto unsupported=unavailable.get();
        require(returned&&FAILED(unsupported),"unavailable OFA drained a gated queue or falsely generated");
        require_hresult(synthesizer.reconfigure(xrfg::D3D12OpticalFlowBackend::fidelity_fx,{}),
            "deferred NVIDIA transport can switch before actual flow initialization on WARP");
        require_hresult(synthesizer.submit_copy(capture_c,views,1,&copied_b),"new route deferred copy");
        require_frame_start_gate(synthesizer,"new route deferred copy completion");
    }
    const auto preserved_fence=synthesizer.submission_fence(copied_b);
    xrfg::D3D12FrameSynthesisTicket genuine_prime{};
    require_hresult(synthesizer.submit_prime(capture_c,views,0,&genuine_prime),
        "copy-only to genuine temporal prime");
    require(genuine_prime.previous_serial==0 && genuine_prime.current_serial==capture_c.serial &&
        genuine_prime.fence_value>copied_b.fence_value,
        "genuine prime ticket was altered by prior AFW copies");
    require(preserved_fence && synthesizer.submission_fence(copied_b).Get()==preserved_fence.Get() &&
        synthesizer.ticket_available(copied_b)==S_OK,"lazy upgrade invalidated a completed publication fence/ticket");
    require_frame_start_gate(synthesizer,"genuine prime completion after copies");
    require_readback_matches(fixture,destinations[0].Get(),pattern_c,
        "genuine prime current C",D3D12_RESOURCE_STATE_RENDER_TARGET);
    require_hresult(synthesizer.retire_previous(),"genuine prime retirement after copies");
    require_hresult(synthesizer.wait_for_idle(),"copy-only synthesizer drain");
    require_hresult(history->invalidate(),"copy-only leases released before invalidate");
}

void test_rolling_frame_synthesizer(D3D12WarpFixture& fixture) {
    std::array<ComPtr<ID3D12Resource>, 3> sources{
        create_source_texture(fixture),
        create_source_texture(fixture),
        create_source_texture(fixture),
    };
    std::array<ComPtr<ID3D12Resource>, 3> current_destinations{
        create_source_texture(fixture),
        create_source_texture(fixture),
        create_source_texture(fixture),
    };
    std::array<ComPtr<ID3D12Resource>, 3> synthetic_destinations{
        create_source_texture(fixture),
        create_source_texture(fixture),
        create_source_texture(fixture),
    };
    std::array<ID3D12Resource*, 3> source_pointers{
        sources[0].Get(),
        sources[1].Get(),
        sources[2].Get(),
    };
    std::array<ID3D12Resource*, 3> current_destination_pointers{
        current_destinations[0].Get(),
        current_destinations[1].Get(),
        current_destinations[2].Get(),
    };
    std::array<ID3D12Resource*, 3> synthetic_destination_pointers{
        synthetic_destinations[0].Get(),
        synthetic_destinations[1].Get(),
        synthetic_destinations[2].Get(),
    };

    const StereoPattern pattern_a = make_solid_pattern({
        RgbaBytes{16, 40, 72, 255},
        RgbaBytes{32, 56, 88, 255},
    });
    const StereoPattern pattern_b = make_solid_pattern({
        RgbaBytes{80, 104, 136, 255},
        RgbaBytes{96, 120, 152, 255},
    });
    const StereoPattern pattern_c = make_solid_pattern({
        RgbaBytes{160, 184, 208, 255},
        RgbaBytes{176, 200, 224, 255},
    });
    const StereoPattern pattern_d = make_solid_pattern({
        RgbaBytes{24, 112, 200, 255},
        RgbaBytes{48, 136, 224, 255},
    });
    upload_pattern(fixture, sources[0].Get(), pattern_a);
    upload_pattern(fixture, sources[1].Get(), pattern_b);
    upload_pattern(fixture, sources[2].Get(), pattern_c);

    auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
    require(
        operation_succeeded(history->initialize(
            fixture.device(),
            fixture.queue(),
            std::span<ID3D12Resource* const>(source_pointers.data(), source_pointers.size()),
            D3D12_RESOURCE_STATE_RENDER_TARGET)),
        "rolling synthesizer history initialization failed");

    xrfg::D3D12FrameSynthesizer synthesizer;
    require(
        operation_succeeded(synthesizer.initialize(
            fixture.device(),
            fixture.queue(),
            history,
            std::span<ID3D12Resource* const>(
                current_destination_pointers.data(),
                current_destination_pointers.size()),
            std::span<ID3D12Resource* const>(
                synthetic_destination_pointers.data(),
             synthetic_destination_pointers.size()),
            kFormat,
            D3D12_RESOURCE_STATE_RENDER_TARGET)),
        "rolling frame synthesizer initialization failed");
    require(synthesizer.initialized(), "rolling frame synthesizer did not report initialized");
    const ReprojectionViews static_views = make_reprojection_views();

    xrfg::D3D12FrameSynthesizer invalid_synthesizer;
    require(
        FAILED(invalid_synthesizer.initialize(
            fixture.device(),
            fixture.queue(),
            history,
            std::span<ID3D12Resource* const>(
                current_destination_pointers.data(),
                current_destination_pointers.size()),
            {},
            kFormat,
            D3D12_RESOURCE_STATE_RENDER_TARGET)),
        "synthesizer accepted an empty synthetic-destination set");

    ComPtr<ID3D12Fence> gate;
    require_hresult(
        fixture.device()->CreateFence(
            0,
            D3D12_FENCE_FLAG_NONE,
            IID_PPV_ARGS(gate.GetAddressOf())),
        "ID3D12Device::CreateFence(synthesis gate)");
    require_hresult(
        fixture.queue()->Wait(gate.Get(), 1),
        "ID3D12CommandQueue::Wait(synthesis gate)");

    xrfg::D3D12HistoryCaptureTicket capture_a{};
    require(
        operation_succeeded(history->capture(0, &capture_a)) &&
            operation_succeeded(history->commit(capture_a)),
        "prime capture A failed");
    require(
        capture_a.serial == 1 && capture_a.slot == 0 && capture_a.source_index == 0,
        "prime capture A chronology is incorrect");

    xrfg::D3D12FrameSynthesisTicket invalid_prime{};
    require(
        FAILED(synthesizer.submit_prime(
            capture_a,
            std::span<const xrfg::D3D12ReprojectionView>(static_views.data(), 1),
            0,
            &invalid_prime)) &&
            invalid_prime.current_serial == 0 && invalid_prime.fence_value == 0,
        "prime accepted incomplete per-eye camera metadata");
    require(
        FAILED(synthesizer.submit_prime(
            capture_a,
            static_views,
            static_cast<std::uint32_t>(current_destinations.size()),
            &invalid_prime)) &&
            invalid_prime.current_serial == 0 && invalid_prime.fence_value == 0,
        "out-of-range prime submission was not rejected atomically");

    struct SynthesisOutcome {
        HRESULT result{E_FAIL};
        xrfg::D3D12FrameSynthesisTicket ticket{};
    };
    std::future<SynthesisOutcome> prime_future = std::async(
        std::launch::async,
        [&synthesizer, &capture_a, &static_views] {
            SynthesisOutcome outcome{};
            outcome.result =
                synthesizer.submit_prime(capture_a, static_views, 2, &outcome.ticket);
            return outcome;
        });
    if (prime_future.wait_for(std::chrono::milliseconds(500)) !=
        std::future_status::ready) {
        require_hresult(gate->Signal(1), "ID3D12Fence::Signal(prime timeout cleanup)");
        (void)prime_future.get();
        fail("prime submission blocked the CPU on GPU completion");
    }
    const SynthesisOutcome prime = prime_future.get();
    require(operation_succeeded(prime.result), "asynchronous prime submission failed");
    require(
        prime.ticket.previous_serial == 0 &&
            prime.ticket.current_serial == capture_a.serial &&
            prime.ticket.fence_value != 0 &&
            prime.ticket.synthetic_destination_index ==
                std::numeric_limits<std::uint32_t>::max() &&
            prime.ticket.current_destination_index == 2,
        "prime synthesis ticket is incorrect");

    xrfg::D3D12HistoryCaptureTicket capture_b{};
    require(
        operation_succeeded(history->capture(1, &capture_b)) &&
            operation_succeeded(history->commit(capture_b)),
        "pair capture B failed while prime work was queued");
    require(
        capture_b.serial == 2 && capture_b.slot == 1 && capture_b.source_index == 1 &&
            capture_b.fence_value > capture_a.fence_value,
        "capture B chronology is incorrect");

    xrfg::D3D12FrameSynthesisTicket invalid_pair{};
    const ReprojectionViews mismatched_target_views = make_reprojection_views(0.05F);
    require(
        FAILED(synthesizer.submit_pair(
            capture_b,
            static_views,
            mismatched_target_views,
            0,
            0,
            &invalid_pair)) &&
            invalid_pair.current_serial == 0 && invalid_pair.fence_value == 0,
        "synthesizer accepted a target camera different from render pose B");
    require(
        FAILED(synthesizer.submit_pair(
            capture_b,
            static_views,
            static_views,
            static_cast<std::uint32_t>(synthetic_destinations.size()),
            0,
            &invalid_pair)) &&
            invalid_pair.current_serial == 0 && invalid_pair.fence_value == 0,
        "out-of-range pair submission was not rejected atomically");

    // Release the deliberately blocked queue, then model V090's frame-start
    // gate before advancing the temporal pair. Submission itself remains
    // nonblocking and cannot accumulate another complete transaction.
    require_hresult(gate->Signal(1), "ID3D12Fence::Signal(synthesis gate)");
    require(
        operation_succeeded(synthesizer.wait_for_previous_submission(500)),
        "frame-start synthesis gate did not settle the asynchronous prime");

    std::future<SynthesisOutcome> pair_future = std::async(
        std::launch::async,
        [&synthesizer, &capture_b, &static_views] {
            SynthesisOutcome outcome{};
            outcome.result = synthesizer.submit_pair(
                capture_b,
                static_views,
                static_views,
                2,
                1,
                &outcome.ticket);
            return outcome;
        });
    if (pair_future.wait_for(std::chrono::milliseconds(500)) !=
        std::future_status::ready) {
        require_hresult(gate->Signal(1), "ID3D12Fence::Signal(pair timeout cleanup)");
        (void)pair_future.get();
        fail("pair submission blocked the CPU on GPU completion");
    }
    const SynthesisOutcome pair_ab = pair_future.get();
    require(operation_succeeded(pair_ab.result), "asynchronous A/B pair submission failed");
    require(
        pair_ab.ticket.previous_serial == capture_a.serial &&
            pair_ab.ticket.current_serial == capture_b.serial &&
            pair_ab.ticket.fence_value > prime.ticket.fence_value &&
            pair_ab.ticket.work_slot != prime.ticket.work_slot &&
            pair_ab.ticket.synthetic_destination_index == 2 &&
            pair_ab.ticket.current_destination_index == 1,
        "A/B synthesis ticket is incorrect");

    require(
        operation_succeeded(synthesizer.wait_for_previous_submission(500)),
        "frame-start synthesis gate did not settle the A/B pair");
    xrfg::D3D12FrameSynthesisTicket repeated_pair{};
    const ReprojectionViews repeated_views = make_reprojection_views(0.025F);
    require(
        operation_succeeded(synthesizer.submit_pair(
            capture_b,
            repeated_views,
            repeated_views,
            0,
            0,
            &repeated_pair)) &&
            repeated_pair.previous_serial == capture_b.serial &&
            repeated_pair.current_serial == capture_b.serial &&
            repeated_pair.fence_value > pair_ab.ticket.fence_value &&
            repeated_pair.synthetic_destination_index == 0 &&
            repeated_pair.current_destination_index == 0,
        "rolling synthesizer did not reuse an unchanged eye capture");

    xrfg::D3D12HistoryCaptureTicket capture_c{};
    require(
        operation_succeeded(history->capture(2, &capture_c)) &&
            operation_succeeded(history->commit(capture_c)),
        "third rolling slot did not accept C while A/B work was in flight");
    require(
        capture_c.serial == 3 && capture_c.slot == 2 && capture_c.source_index == 2 &&
            capture_c.fence_value > capture_b.fence_value,
        "capture C did not preserve A0/B1/C2 rolling chronology");

    fixture.execute_and_wait([](ID3D12GraphicsCommandList*) {});

    require_readback_matches(
        fixture,
        current_destinations[2].Get(),
        pattern_a,
        "prime current A",
        D3D12_RESOURCE_STATE_RENDER_TARGET);
    require_readback_matches(
        fixture,
        current_destinations[1].Get(),
        pattern_b,
        "pair current B",
        D3D12_RESOURCE_STATE_RENDER_TARGET);
    const StereoPattern synthetic_ab = readback_pattern(
        fixture,
        synthetic_destinations[2].Get(),
        D3D12_RESOURCE_STATE_RENDER_TARGET);
    require(
        synthetic_ab != pattern_a && synthetic_ab != pattern_b,
        "A/B synthetic output did not remain temporally distinct");
    require_source_is_render_target(fixture, sources[0].Get());
    require_source_is_render_target(fixture, sources[1].Get());
    require_readback_matches(
        fixture,
        current_destinations[0].Get(),
        pattern_b,
        "repeated current B",
        D3D12_RESOURCE_STATE_RENDER_TARGET);

    xrfg::D3D12FrameSynthesisTicket pair_bc{};
    require(
        operation_succeeded(synthesizer.submit_pair(
            capture_c,
            static_views,
            static_views,
            0,
            0,
            &pair_bc)),
        "B/C rolling pair submission failed");
    require(
        pair_bc.previous_serial == capture_b.serial &&
            pair_bc.current_serial == capture_c.serial &&
            pair_bc.fence_value > pair_ab.ticket.fence_value &&
            pair_bc.synthetic_destination_index == 0 &&
            pair_bc.current_destination_index == 0,
        "B/C synthesis ticket is incorrect");

    fixture.execute_and_wait([](ID3D12GraphicsCommandList*) {});
    require_readback_matches(
        fixture,
        current_destinations[0].Get(),
        pattern_c,
        "pair current C",
        D3D12_RESOURCE_STATE_RENDER_TARGET);
    const StereoPattern synthetic_bc = readback_pattern(
        fixture,
        synthetic_destinations[0].Get(),
        D3D12_RESOURCE_STATE_RENDER_TARGET);
    require(
        synthetic_bc != pattern_b && synthetic_bc != pattern_c,
        "B/C synthetic output did not remain temporally distinct");
    require_source_is_render_target(fixture, sources[2].Get());

    upload_pattern(fixture, sources[0].Get(), pattern_d);
    xrfg::D3D12HistoryCaptureTicket capture_d{};
    require(
        operation_succeeded(history->capture(0, &capture_d)) &&
            operation_succeeded(history->commit(capture_d)),
        "capture D did not reuse slot zero after synthesis completion");
    require(
        capture_d.serial == 4 && capture_d.slot == 0 && capture_d.source_index == 0 &&
            capture_d.fence_value > capture_c.fence_value,
        "capture D did not preserve A0/B1/C2/D0 rolling chronology");

    xrfg::D3D12FrameSynthesisTicket repeated_c{};
    require(
        operation_succeeded(synthesizer.submit_pair(
            capture_c,
            static_views,
            static_views,
            1,
            1,
            &repeated_c)) &&
            repeated_c.previous_serial == capture_c.serial &&
            repeated_c.current_serial == capture_c.serial &&
            repeated_c.fence_value > pair_bc.fence_value,
        "rolling synthesizer did not retain a repeated capture after an advancing pair");
    fixture.execute_and_wait([](ID3D12GraphicsCommandList*) {});
    require_readback_matches(
        fixture,
        current_destinations[1].Get(),
        pattern_c,
        "repeated current C",
        D3D12_RESOURCE_STATE_RENDER_TARGET);

    require(
        operation_succeeded(synthesizer.retire_previous()),
        "rolling previous retirement failed");
    require(
        operation_succeeded(synthesizer.retire_previous()),
        "rolling previous retirement was not idempotent");
    require(operation_succeeded(synthesizer.wait_for_idle()), "synthesizer drain failed");

    CaptureResources history_b = acquire_capture_for_inspection(*history, capture_b);
    fixture.wait_for_fence(history_b.fence.Get(), capture_b.fence_value);
    require_readback_matches(
        fixture,
        history_b.resource.Get(),
        pattern_b,
        "history B after rolling synthesis");
    retire_completed_inspection(fixture, *history, history_b);

    CaptureResources history_c = acquire_capture_for_inspection(*history, capture_c);
    fixture.wait_for_fence(history_c.fence.Get(), capture_c.fence_value);
    require_readback_matches(
        fixture,
        history_c.resource.Get(),
        pattern_c,
        "history C after rolling synthesis");
    retire_completed_inspection(fixture, *history, history_c);
    CaptureResources history_d = acquire_capture_for_inspection(*history, capture_d);
    fixture.wait_for_fence(history_d.fence.Get(), capture_d.fence_value);
    require_readback_matches(
        fixture,
        history_d.resource.Get(),
        pattern_d,
        "history D after rolling synthesis");
    retire_completed_inspection(fixture, *history, history_d);
    require(operation_succeeded(history->wait_for_idle()), "synthesis leases did not retire");

    xrfg::D3D12HistoryConsumerLease stale_lease{};
    ID3D12Resource* stale_resource = nullptr;
    ID3D12Fence* stale_fence = nullptr;
    require(
        FAILED(history->acquire_consumer(
            capture_a,
            &stale_lease,
            &stale_resource,
            &stale_fence)) &&
            stale_resource == nullptr && stale_fence == nullptr,
        "overwritten capture A remained consumable after serial 3");

    require(operation_succeeded(history->invalidate()), "synthesis history invalidate failed");
}

void test_stereo_motion_synthesis_beats_same_pixel_blend(
    D3D12WarpFixture& fixture,
    xrfg::D3D12OpticalFlowBackend backend =
        xrfg::D3D12OpticalFlowBackend::fidelity_fx,
    bool validate_repeated_capture = false,
    xrfg::D3D12NvidiaOpticalFlowOptions nvidia_options = {},
    StereoPattern* midpoint_reference=nullptr, unsigned ofr_mask=3) {
    constexpr UINT kMotionWidth = 1024;
    constexpr UINT kMotionHeight = 512;
    constexpr UINT kEvaluationMargin = 32;

    std::array<ComPtr<ID3D12Resource>, 2> sources{
        create_source_texture(fixture, kMotionWidth, kMotionHeight),
        create_source_texture(fixture, kMotionWidth, kMotionHeight),
    };
    std::array<ComPtr<ID3D12Resource>, 2> current_destinations{
        create_source_texture(fixture, kMotionWidth, kMotionHeight),
        create_source_texture(fixture, kMotionWidth, kMotionHeight),
    };
    std::array<ComPtr<ID3D12Resource>, 1> synthetic_destinations{
        create_source_texture(fixture, kMotionWidth, kMotionHeight),
    };
    std::array<ID3D12Resource*, 2> source_pointers{
        sources[0].Get(),
        sources[1].Get(),
    };
    std::array<ID3D12Resource*, 2> current_destination_pointers{
        current_destinations[0].Get(),
        current_destinations[1].Get(),
    };
    std::array<ID3D12Resource*, 1> synthetic_destination_pointers{
        synthetic_destinations[0].Get(),
    };

    const StereoPattern previous = translated_motion_pattern(
        kMotionWidth,
        kMotionHeight,
        {0, 0});
    const StereoPattern current = translated_motion_pattern(
        kMotionWidth,
        kMotionHeight,
        {16, -16});
    const StereoPattern expected_midpoint = translated_motion_pattern(
        kMotionWidth,
        kMotionHeight,
        {8, -8});
    const StereoPattern same_pixel_blend = midpoint_pattern(previous, current);
    upload_pattern(fixture, sources[0].Get(), previous);
    upload_pattern(fixture, sources[1].Get(), current);

    auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
    require(
        operation_succeeded(history->initialize(
            fixture.device(),
            fixture.queue(),
            std::span<ID3D12Resource* const>(source_pointers.data(), source_pointers.size()),
            D3D12_RESOURCE_STATE_RENDER_TARGET)),
        "motion synthesis history initialization failed");

    xrfg::D3D12FrameSynthesizer synthesizer;
    require(
        operation_succeeded(synthesizer.initialize(
            fixture.device(),
            fixture.queue(),
            history,
            std::span<ID3D12Resource* const>(
                current_destination_pointers.data(),
                current_destination_pointers.size()),
            std::span<ID3D12Resource* const>(
                synthetic_destination_pointers.data(),
                synthetic_destination_pointers.size()),
            kFormat,
            D3D12_RESOURCE_STATE_RENDER_TARGET,
            backend,
            nvidia_options,
            backend == xrfg::D3D12OpticalFlowBackend::nvidia)),
        "motion frame synthesizer initialization failed");
    if (backend == xrfg::D3D12OpticalFlowBackend::nvidia &&
        GetEnvironmentVariableW(L"XRFG_DISABLE_NVOF_SHARED_CONTEXT", nullptr, 0) == 0) {
        require(synthesizer.nvidia_shared_context_active() && synthesizer.nvidia_context_count() == 1U,
            "stereo Texture2DArray NVOF did not share 1 NvOFHandle context across eyes");
    }
    auto static_views = make_reprojection_views();
    for(UINT eye=0;eye<kEyeCount;++eye)static_views[eye].logical_eye=eye;

    xrfg::D3D12HistoryCaptureTicket capture_a{};
    require(
        operation_succeeded(history->capture(0, &capture_a)) &&
            operation_succeeded(history->commit(capture_a)),
        "motion capture A failed");
    xrfg::D3D12FrameSynthesisTicket prime{};
    require(
        operation_succeeded(
            synthesizer.submit_prime(capture_a, static_views, 0, &prime)),
        "motion prime submission failed");
    require_frame_start_gate(synthesizer, "embedded test frame-start gate");
    if(backend==xrfg::D3D12OpticalFlowBackend::nvidia) {
        xrfg::D3D12NvidiaGpuTiming prime_timing{};
        require(synthesizer.consume_nvidia_gpu_timing(&prime_timing)==S_FALSE,
            "transport/prime exposed an unresolved GPU generation interval");
    }


    xrfg::D3D12HistoryCaptureTicket capture_b{};
    require(
        operation_succeeded(history->capture(1, &capture_b)) &&
            operation_succeeded(history->commit(capture_b)),
        "motion capture B failed");
    require(
        capture_a.serial == 1 && capture_a.slot == 0 &&
            capture_b.serial == 2 && capture_b.slot == 1,
        "motion pair history chronology is incorrect");
    xrfg::D3D12FrameSynthesisTicket pair{};
    require(
        operation_succeeded(synthesizer.submit_pair(
            capture_b,
            static_views,
            static_views,
            0,
            1,
            &pair, std::nullopt, {}, nvidia_options.ofr, .5F, {}, std::nullopt, false, ofr_mask)),
        "motion A/B pair submission failed");
    require(
        pair.previous_serial == capture_a.serial &&
            pair.current_serial == capture_b.serial,
        "motion pair synthesis ticket is incorrect");
    require_hresult(synthesizer.wait_for_previous_submission(30000),"endpoint test waits its own complete output receipt");
    const StereoPattern actual_current = readback_pattern(
        fixture,
        current_destinations[1].Get(),
        D3D12_RESOURCE_STATE_RENDER_TARGET);
    const StereoPattern actual_synthetic = readback_pattern(
        fixture,
        synthetic_destinations[0].Get(),
        D3D12_RESOURCE_STATE_RENDER_TARGET);
    if(nvidia_options.ofr) {
        require(midpoint_reference!=nullptr,"OFR needs an independent midpoint reference");
        require(pair.synthetic_fence_value==pair.fence_value,"OFR exposes an early, incomplete synthetic receipt");
        const unsigned newer=nvidia_options.ofr_swap?0:1,older=newer^1;
        if(ofr_mask==3) {
            require(actual_synthetic[newer]==previous[newer],"OFR first endpoint is not raw A's same eye");
            require(actual_current[older]==current[older],"OFR second endpoint changed B's other eye");
            require(actual_current[newer]==(*midpoint_reference)[newer],"OFR second eye is not the original same-eye midpoint");
            require(actual_synthetic[older]==(*midpoint_reference)[older],"OFR first eye is not the original same-eye midpoint");
        } else {
            require(actual_synthetic==*midpoint_reference,"Alternating delivery changed the coherent midpoint");
            require(actual_current==current,"Alternating delivery must not rewrite the unused endpoint");
        }
        if(validate_repeated_capture) {
            xrfg::D3D12FrameSynthesisTicket held{};
            require_hresult(synthesizer.submit_pair(capture_b,static_views,static_views,0,0,&held,
                std::nullopt,{},false,.5F,{},std::nullopt,false,1),"AER held peer submission");
            require_hresult(synthesizer.wait_for_previous_submission(30000),"AER held peer completion");
            require(held.held_capture && held.aer_retimed,"AER recognizes the unchanged resource as a held peer");
            const auto held_current=readback_pattern(fixture,current_destinations[0].Get(),D3D12_RESOURCE_STATE_RENDER_TARGET);
            require(held_current==current,"AER held peer comes from raw current history, not a rewritten earlier output");
        }
        require(operation_succeeded(synthesizer.wait_for_idle()),"OFR drain failed");
        fixture.require_no_debug_errors();return;
    }
    if(midpoint_reference)*midpoint_reference=actual_synthetic;
    if(nvidia_options.rife_model>=0) {
        require(actual_current==current,"RIFE baseline B remains exact");
        require(actual_synthetic!=previous && actual_synthetic!=current,"RIFE baseline generated actual intermediate content");
        require_hresult(synthesizer.wait_for_idle(),"RIFE baseline drain");fixture.require_no_debug_errors();return;
    }

    require(actual_current == current, "motion current output is not a bit-exact copy of B");
    require(
        actual_synthetic != previous && actual_synthetic != current,
        "motion synthetic output duplicates one of its inputs");
    require(
        actual_synthetic != same_pixel_blend,
        "motion synthetic output ignored the optical-flow field");

    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        const double synthetic_error = mean_absolute_rgb_error(
            actual_synthetic,
            expected_midpoint,
            kMotionWidth,
            kMotionHeight,
            eye,
            kEvaluationMargin);
        const double blend_error = mean_absolute_rgb_error(
            same_pixel_blend,
            expected_midpoint,
            kMotionWidth,
            kMotionHeight,
            eye,
            kEvaluationMargin);
        const double previous_duplicate_error = mean_absolute_rgb_error(
            previous,
            expected_midpoint,
            kMotionWidth,
            kMotionHeight,
            eye,
            kEvaluationMargin);
        const double current_duplicate_error = mean_absolute_rgb_error(
            current,
            expected_midpoint,
            kMotionWidth,
            kMotionHeight,
            eye,
            kEvaluationMargin);
        std::cout << "motion eye=" << eye
                  << " synthetic_mae=" << synthetic_error
                  << " blend_mae=" << blend_error
                  << " previous_mae=" << previous_duplicate_error
                  << " current_mae=" << current_duplicate_error
                  << '\n';
        require(
            synthetic_error <= blend_error * 1.10 &&
                synthetic_error < previous_duplicate_error &&
                synthetic_error < current_duplicate_error,
            "motion midpoint is less stable than blend/duplicates for eye " +
                std::to_string(eye) +
                ": synthetic=" + std::to_string(synthetic_error) +
                " blend=" + std::to_string(blend_error));
    }

    require_source_is_render_target(fixture, sources[0].Get());
    require_source_is_render_target(fixture, sources[1].Get());
    if (validate_repeated_capture) {
        const ReprojectionViews repeated_views = static_views;
        xrfg::D3D12FrameSynthesisTicket repeated{};
        require(
            operation_succeeded(synthesizer.submit_pair(
                capture_b,
                repeated_views,
                repeated_views,
                0,
                0,
                &repeated)) &&
                repeated.previous_serial == capture_b.serial &&
                repeated.current_serial == capture_b.serial &&
                repeated.fence_value > pair.fence_value,
            "motion synthesizer did not accept an unchanged capture");
        require(
            operation_succeeded(synthesizer.wait_for_idle()),
            "repeated motion synthesis drain failed");
        fixture.require_no_debug_errors();
        const StereoPattern repeated_current = readback_pattern(
            fixture,
            current_destinations[0].Get(),
            D3D12_RESOURCE_STATE_RENDER_TARGET);
        require(
            repeated_current == current,
            "repeated motion current output is not a bit-exact copy of B");
        const StereoPattern repeated_synthetic = readback_pattern(
            fixture,
            synthetic_destinations[0].Get(),
            D3D12_RESOURCE_STATE_RENDER_TARGET);
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            const double repeated_error = mean_absolute_rgb_error(
                repeated_synthetic,
                current,
                kMotionWidth,
                kMotionHeight,
                eye,
                kEvaluationMargin);
            require(
                repeated_error < 0.5,
                "repeated capture pose synthesis is unstable for eye " +
                    std::to_string(eye) + ": error=" +
                    std::to_string(repeated_error));
        }
    } else {
        require(
            operation_succeeded(synthesizer.wait_for_idle()),
            "motion synthesis drain failed");
    }
    if (backend == xrfg::D3D12OpticalFlowBackend::nvidia) {
        xrfg::D3D12NvidiaGpuTiming timing{};
        require(
            synthesizer.consume_nvidia_gpu_timing(&timing) == S_OK &&
                timing.previous_serial == capture_a.serial &&
                timing.current_serial == capture_b.serial &&
                timing.eye_count == kEyeCount &&
                timing.total_microseconds >=
                    timing.pack_microseconds +
                        timing.composition_microseconds,
            "NVIDIA GPU timing did not resolve the measured stereo pair");
        std::cout << "nvidia gpu pack_us=" << timing.pack_microseconds
                  << " eye0_us=" << timing.eye0_microseconds
                  << " eye1_us=" << timing.eye1_microseconds
                  << " composition_us=" << timing.composition_microseconds
                  << " total_us=" << timing.total_microseconds << '\n';
    }
    require(operation_succeeded(history->invalidate()), "motion history invalidate failed");
}

void test_dlss_motion_vector_per_eye_swapchains(D3D12WarpFixture& fixture) {
    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::configure_dlss_motion_vector_tracking(true);
    constexpr UINT width = 64;
    constexpr UINT height = 32;
    const auto create_texture = [&](UINT texture_width, UINT texture_height) {
        D3D12_RESOURCE_DESC description =
            stereo_texture_description(texture_width, texture_height);
        description.DepthOrArraySize = 1;
        description.Flags = D3D12_RESOURCE_FLAG_NONE;
        const D3D12_HEAP_PROPERTIES properties = heap_properties(D3D12_HEAP_TYPE_DEFAULT);
        ComPtr<ID3D12Resource> texture;
        require_hresult(fixture.device()->CreateCommittedResource(
            &properties, D3D12_HEAP_FLAG_NONE, &description,
            D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(texture.GetAddressOf())),
            "create per-eye DLSS texture");
        return texture;
    };
    const auto left_output = create_texture(width, height);
    const auto right_output = create_texture(width, height);
    const auto motion = create_texture(width, height / 2);
    const auto left_xr = create_texture(width, height);
    const auto right_xr = create_texture(width, height);
    const auto publish = [&](std::uint64_t stream, ID3D12Resource* eye_output, UINT motion_x = 0) {
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* command_list) {
            xrfg::publish_dlss_motion_vectors({
                stream, eye_output, motion.Get(), fixture.queue(), 0, 0, width, height,
                motion_x, 0, width / 2, height / 2, 1.0F, 1.0F, 0.0F, 0.0F,
                D3D12_RESOURCE_STATE_COMMON, false, false, command_list});
        });
    };

    // Right-eye first discovery: input offsets override first-seen order.
    // Autonomous retains full-resource snapshots and their native rectangles.
    for (int frame = 0; frame < 2; ++frame) {
        publish(622, right_output.Get(), width / 2);
        publish(611, left_output.Get());
    }
    const auto left = xrfg::resolve_dlss_motion_vectors(left_xr.Get(), fixture.queue(), 0);
    const auto right = xrfg::resolve_dlss_motion_vectors(right_xr.Get(), fixture.queue(), 1);
    require(left && right && left->eye_count == 1 && right->eye_count == 1 &&
            left->eyes[0]->stream == 611 && right->eyes[0]->stream == 622 &&
            left->eyes[0]->serial == 2 && right->eyes[0]->serial == 2,
        "per-eye swapchains did not each take their own eye's DLSS evaluation");
    require(right->eyes[0]->motion_x == width / 2 &&
            right->eyes[0]->source_motion_x == width / 2 &&
            right->eyes[0]->motion_vectors->GetDesc().Width == width,
        "eye ordering changed Autonomous's full snapshot/native rectangle contract");
    // The right eye evaluated first this frame: the eyes stay put.
    publish(622, right_output.Get(), width / 2);
    publish(611, left_output.Get());
    const auto left_again = xrfg::resolve_dlss_motion_vectors(left_xr.Get(), fixture.queue(), 0);
    const auto right_again = xrfg::resolve_dlss_motion_vectors(right_xr.Get(), fixture.queue(), 1);
    require(left_again && right_again && left_again->eyes[0]->stream == 611 &&
            right_again->eyes[0]->stream == 622 && left_again->eyes[0]->serial == 3 &&
            right_again->eyes[0]->serial == 3,
        "per-eye swapchains swapped eyes with this frame's evaluation order");
    // Without the eye, the newest as before.
    const auto unknown = xrfg::resolve_dlss_motion_vectors(right_xr.Get(), fixture.queue());
    require(unknown && unknown->eyes[0]->stream == 611,
        "an image of unknown eye no longer took the newest evaluation");
    // An evaluation written straight into the image is that image's.
    publish(611, left_xr.Get());
    publish(622, right_output.Get(), width / 2);
    const auto direct = xrfg::resolve_dlss_motion_vectors(left_xr.Get(), fixture.queue(), 1);
    require(direct && direct->eyes[0]->stream == 611 && direct->eyes[0]->serial == 4,
        "an evaluation whose output is the image did not go to that image");
    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::retire_dlss_motion_vector_stream(611);
    xrfg::retire_dlss_motion_vector_stream(622);
    xrfg::configure_dlss_motion_vector_tracking(true);

    // One DLSS feature for both eyes, evaluated left then right: each eye
    // sees every other serial.
    publish(633, left_output.Get());
    require(!xrfg::resolve_dlss_motion_vectors(right_xr.Get(), fixture.queue(), 1),
        "first left evaluation was incorrectly borrowed by the right eye");
    const auto first_left = xrfg::resolve_dlss_motion_vectors(left_xr.Get(), fixture.queue(), 0);
    require(first_left && first_left->eyes[0]->serial == 1,
        "the left eye did not take the first evaluation of one shared stream");
    publish(633, right_output.Get(), width / 2);
    publish(633, left_output.Get());
    const auto half = xrfg::resolve_dlss_motion_vectors(right_xr.Get(), fixture.queue(), 1);
    require(!half, "the right eye took the previous frame's evaluation of a shared stream");
    publish(633, right_output.Get(), width / 2);
    const auto shared_left = xrfg::resolve_dlss_motion_vectors(left_xr.Get(), fixture.queue(), 0);
    const auto shared_right = xrfg::resolve_dlss_motion_vectors(right_xr.Get(), fixture.queue(), 1);
    require(shared_left && shared_right && shared_left->eyes[0]->serial == 3 &&
            shared_right->eyes[0]->serial == 4 &&
            shared_left->eyes[0]->previous_serial == 1 &&
            shared_right->eyes[0]->previous_serial == 2,
        "one shared DLSS stream did not give each eye its own evaluation");
    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::retire_dlss_motion_vector_stream(633);
}

// MSFS 2024's foveated rendering, ported from 0.2's V515: DLSS once per
// view, four a frame - per eye a periphery over the whole field at a
// fraction of its pixels and an inset - none the size of an eye image. Each
// eye takes the stream whose camera covers its field, placed scaled.
void test_view_placed_dlss_guides(D3D12WarpFixture& fixture) {
    {
        xrfg::DlssMotionVectorFrame guide{};
        guide.placed=true;guide.motion_width=934;guide.motion_height=856;
        guide.depth_width=1868;guide.depth_height=1712;
        guide.placed_motion_rect={0,0,934,856};
        auto regions=xrfg::fsr_guide_regions(guide);
        require(regions && regions->depth[2]==1868 && regions->motion[3]==856,
            "FSR must keep independent full-field periphery depth/motion grids");
        guide.placed_motion_rect={4,8,920,840};
        regions=xrfg::fsr_guide_regions(guide);
        require(regions && regions->depth[0]==8 && regions->depth[1]==16 && regions->depth[2]==1840,
            "FSR integer crop must preserve field correspondence");
        guide.placed_motion_rect[0]=4.25F;
        require(!xrfg::fsr_guide_regions(guide),"FSR must not round a fractional field into wrong texels");
        guide.placed_motion_rect={0,0,935,856};
        require(!xrfg::fsr_guide_regions(guide),"FSR cannot read outside this eye's motion domain");
        guide.placed_motion_rect={0,0,934,std::numeric_limits<float>::quiet_NaN()};
        require(!xrfg::fsr_guide_regions(guide),"FSR nonfinite mapping is invalid");
    }

    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::retire_disabled_dlss_motion_vector_resources();
    xrfg::configure_dlss_motion_vector_tracking(true);
    // A D3D-style row-vector projection with these edge tangents (w = z).
    const auto projection = [](float left, float right, float up, float down) {
        std::array<float, 16> m{};
        m[0] = 2.0F / (right - left);
        m[5] = 2.0F / (up - down);
        m[8] = -(right + left) / (right - left);
        m[9] = -(up + down) / (up - down);
        m[10] = 0.0F;
        m[11] = 1.0F;
        m[14] = 0.1F;
        return m;
    };
    {
        xrfg::DlssMotionVectorFrame frame{};
        frame.camera_matrices_valid = true;
        frame.camera_view_to_clip = projection(-1.25F, 0.95F, 1.1F, -1.3F);
        const auto g = xrfg::dlss_view_geometry(frame);
        require(g.known && std::fabs(g.tan_left + 1.25F) < 1e-4F && std::fabs(g.tan_right - 0.95F) < 1e-4F &&
                std::fabs(g.tan_up - 1.1F) < 1e-4F && std::fabs(g.tan_down + 1.3F) < 1e-4F,
            "the edge tangents of an asymmetric projection were not read back");
        frame.camera_matrices_valid = false;
        require(!xrfg::dlss_view_geometry(frame).known, "a camera without valid matrices had a field");
    }
    const auto texture = [&](UINT width, UINT height) {
        auto description = stereo_texture_description(width, height);
        description.DepthOrArraySize = 1;
        description.Flags = D3D12_RESOURCE_FLAG_NONE;
        const auto properties = heap_properties(D3D12_HEAP_TYPE_DEFAULT);
        ComPtr<ID3D12Resource> resource;
        require_hresult(fixture.device()->CreateCommittedResource(&properties,
            D3D12_HEAP_FLAG_NONE, &description, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(&resource)), "foveated texture");
        return resource;
    };
    const auto periphery_output = texture(96, 96), inset_output = texture(64, 64);
    const auto periphery_motion = texture(48, 48), inset_motion = texture(32, 32);
    struct View { float left, right, up, down; float x; };
    const auto publish = [&](std::uint64_t stream, const View& v, bool periphery) {
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
            xrfg::DlssMotionVectorPublication p{};
            p.stream = stream;
            p.output = periphery ? periphery_output.Get() : inset_output.Get();
            p.motion_vectors = periphery ? periphery_motion.Get() : inset_motion.Get();
            p.output_width = p.output_height = periphery ? 96 : 64;
            p.motion_width = p.motion_height = periphery ? 48 : 32;
            p.producer_queue = fixture.queue(); p.producer_command_list = list;
            p.resource_state = D3D12_RESOURCE_STATE_COMMON;
            p.camera_view_to_clip = projection(v.left, v.right, v.up, v.down);
            p.camera_position = {v.x, 0.0F, 0.0F};
            p.camera_right = {1.0F, 0.0F, 0.0F};
            p.camera_up = {0.0F, 1.0F, 0.0F};
            p.camera_forward = {0.0F, 0.0F, 1.0F};
            p.camera_data_valid = p.camera_matrices_valid = true;
            require(xrfg::publish_dlss_motion_vectors(p) != nullptr, "foveated publication failed");
        });
        return xrfg::dlss_motion_vector_publications();
    };
    // Canted eyes, each wider outward. The peripheries reach a little past
    // their eye's field; the insets sit inside it.
    const View left_eye{-1.2F, 0.9F, 1.0F, -1.2F, -0.03F}, right_eye{-0.9F, 1.2F, 1.0F, -1.2F, 0.03F};
    const View left_periphery{-1.25F, 0.95F, 1.05F, -1.25F, -0.03F};
    const View right_periphery{-0.95F, 1.25F, 1.05F, -1.25F, 0.03F};
    const View left_inset{-0.4F, 0.3F, 0.3F, -0.4F, -0.03F}, right_inset{-0.3F, 0.4F, 0.3F, -0.4F, 0.03F};
    // Shift the eye-tracked inset frustum between frame 1 and frame 2 to verify
    // previous-frame inset rect capture for gaze-shift motion compensation.
    const View left_inset_f2{-0.3F, 0.4F, 0.35F, -0.35F, -0.03F}, right_inset_f2{-0.2F, 0.5F, 0.35F, -0.35F, 0.03F};
    const auto eye_view = [](const View& v) {
        return xrfg::DlssEyeView{v.left, v.right, v.up, v.down, 0, 0, 200, 220};
    };
    const std::array<xrfg::DlssEyeView, 2> eyes{eye_view(left_eye), eye_view(right_eye)};
    std::uint64_t release{};
    for (int frame = 0; frame < 2; ++frame) {
        publish(901, frame == 0 ? left_inset : left_inset_f2, false);
        publish(902, right_periphery, true);
        publish(903, left_periphery, true);
        release = publish(904, frame == 0 ? right_inset : right_inset_f2, false);
    }
    const auto placed = xrfg::resolve_view_placed_dlss_guides(fixture.queue(), eyes, {release, release});
    require(placed[0] && placed[1] && placed[0]->eyes[0]->stream == 903 &&
            placed[1]->eyes[0]->stream == 902,
        "each eye did not take the periphery whose camera covers its field");
    const auto& left = *placed[0]->eyes[0];
    // The left eye's field starts 0.05 of the periphery's 2.2 to its right:
    // 48 * 0.05 / 2.2 texels in, and spans 2.1 of the 2.2.
    require(left.placed && left.output_x == 0 && left.output_width == 200 && left.output_height == 220 &&
            std::fabs(left.placed_motion_rect[0] - 48.0F * 0.05F / 2.2F) < 1e-3F &&
            std::fabs(left.placed_motion_rect[2] - 48.0F * 2.1F / 2.2F) < 1e-3F &&
            std::fabs(left.placed_motion_rect[1] - 48.0F * 0.05F / 2.3F) < 1e-3F,
        "the periphery was not placed over the eye's image by its camera");
    const auto mr = xrfg::guide_motion_rect(left);
    require(mr == left.placed_motion_rect, "a placed guide's vectors are not its placed rectangle");
    require(placed[0]->eyes[0]->serial == 2 && placed[1]->eyes[0]->serial == 2,
        "the newest evaluation by the release was not taken");
    // Each eye must also attach its own finer foveated inset stream plus its
    // previous frame's projected origin/extent for eye-tracking compensation.
    const auto& right = *placed[1]->eyes[0];
    require(left.foveated_inset && left.foveated_inset->stream == 901 && left.foveated_inset->serial == 2 &&
            right.foveated_inset && right.foveated_inset->stream == 904 && right.foveated_inset->serial == 2,
        "each eye did not attach its own foveated inset guide");
    const float expected_l_x1 = (-0.4F - (-1.2F)) / 2.1F * 200.0F;
    const float expected_l_x2 = (-0.3F - (-1.2F)) / 2.1F * 200.0F;
    const float expected_l_w = 0.7F / 2.1F * 200.0F;
    require(std::fabs(left.foveated_inset_output_rect[0] - expected_l_x2) < 1e-2F &&
            std::fabs(left.foveated_inset_output_rect[2] - expected_l_w) < 1e-2F &&
            std::fabs(left.foveated_inset_previous_origin[0] - expected_l_x1) < 1e-2F &&
            std::fabs(left.foveated_inset_previous_extent[0] - expected_l_w) < 1e-2F,
        "foveated inset current/previous projected rects did not match eye-tracked gaze shift");
    {
        // The eye's own image matches no stream by size. The lookup xrEndFrame
        // revisits by camera is tentative: its failure must not replace the
        // status the last pair reported (Hybrid 3X/4X showed red although it
        // used the placed guides); an ordinary lookup still reports it.
        const auto eye_image = texture(200, 220);
        xrfg::report_dlss_motion_vector_use();
        const auto tentative = xrfg::resolve_dlss_motion_vectors(eye_image.Get(), fixture.queue(),
            0, release, release, {}, true);
        require(!tentative && xrfg::dlss_motion_vector_statistics().status == xrfg::DlssMotionVectorStatus::used,
            "a tentative lookup by size replaced the guide status");
        const auto reported = xrfg::resolve_dlss_motion_vectors(eye_image.Get(), fixture.queue(),
            0, release, release);
        require(!reported && xrfg::dlss_motion_vector_statistics().status != xrfg::DlssMotionVectorStatus::used,
            "an ordinary lookup by size no longer reports its failure");
    }
    // A release before this frame's evaluations takes the stream's previous.
    const auto earlier = xrfg::resolve_view_placed_dlss_guides(fixture.queue(), eyes, {release - 4, release - 4});
    require(earlier[0] && earlier[0]->eyes[0]->serial == 1, "a release did not bound its eye's evaluation");
    // Without the peripheries no camera covers an eye: neither eye is placed.
    for (const auto stream : {901ULL, 902ULL, 903ULL, 904ULL})
        xrfg::retire_dlss_motion_vector_stream(stream);
    publish(905, left_inset, false);
    const auto inset_only = publish(906, right_inset, false);
    const auto none = xrfg::resolve_view_placed_dlss_guides(fixture.queue(), eyes, {inset_only, inset_only});
    require(!none[0] && !none[1], "an inset that covers no eye was placed");
    // Hybrid fovea-only fallback: with a valid previous frame for gaze-shift
    // compensation, allow_inset_only=true places both eyes' insets while FSR
    // still refuses them and allow_inset_only=false still returns none.
    publish(905, left_inset_f2, false);
    const auto inset_only_f2 = publish(906, right_inset_f2, false);
    const auto none_f2 = xrfg::resolve_view_placed_dlss_guides(fixture.queue(), eyes, {inset_only_f2, inset_only_f2});
    require(!none_f2[0] && !none_f2[1], "fovea-only insets were placed when allow_inset_only=false");
    const auto inset_only_placed = xrfg::resolve_view_placed_dlss_guides(
        fixture.queue(), eyes, {inset_only_f2, inset_only_f2}, true);
    require(inset_only_placed[0] && inset_only_placed[1] &&
            inset_only_placed[0]->eyes[0] && inset_only_placed[1]->eyes[0],
        "fovea-only Hybrid insets were not resolved");
    const auto& io_left = *inset_only_placed[0]->eyes[0];
    const auto& io_right = *inset_only_placed[1]->eyes[0];
    require(io_left.foveated_inset_only && io_right.foveated_inset_only &&
            io_left.placed && io_right.placed &&
            io_left.foveated_inset && io_left.foveated_inset->stream == 905 && io_left.foveated_inset->serial == 2 &&
            io_right.foveated_inset && io_right.foveated_inset->stream == 906 && io_right.foveated_inset->serial == 2,
        "fovea-only inset frames did not bind per-eye streams and foveated_inset_only flag");
    require(std::fabs(io_left.foveated_inset_output_rect[0] - expected_l_x2) < 1e-2F &&
            std::fabs(io_left.foveated_inset_output_rect[2] - expected_l_w) < 1e-2F &&
            std::fabs(io_left.foveated_inset_previous_origin[0] - expected_l_x1) < 1e-2F &&
            std::fabs(io_left.foveated_inset_previous_extent[0] - expected_l_w) < 1e-2F,
        "fovea-only inset current/previous projected rects did not match gaze shift");
    require(!xrfg::fsr_guide_regions(io_left) && !xrfg::fsr_guide_regions(io_right),
        "FSR must refuse fovea-only inset guides");
    xrfg::retire_dlss_motion_vector_stream(905);
    xrfg::retire_dlss_motion_vector_stream(906);
    // A symmetric field both peripheries cover alike: the camera further
    // left is the left eye, whichever was published first.
    const View symmetric{-1.0F, 1.0F, 1.0F, -1.0F, 0.0F};
    View periphery_a{-1.05F, 1.05F, 1.05F, -1.05F, 0.03F}, periphery_b = periphery_a;
    periphery_b.x = -0.03F;
    publish(907, periphery_a, true);
    const auto both = publish(908, periphery_b, true);
    const std::array<xrfg::DlssEyeView, 2> symmetric_eyes{eye_view(symmetric), eye_view(symmetric)};
    const auto sided = xrfg::resolve_view_placed_dlss_guides(fixture.queue(), symmetric_eyes, {both, both});
    require(sided[0] && sided[1] && sided[0]->eyes[0]->stream == 908 && sided[1]->eyes[0]->stream == 907,
        "the camera positions did not decide two equally fitting peripheries");
    // Large world coordinates (~1e6 m) and canted wide-FOV right axes must
    // still separate a 6.4 cm IPD cleanly via delta dot mean_right without
    // float cancellation or rejecting canted displays.
    xrfg::retire_dlss_motion_vector_stream(907);
    xrfg::retire_dlss_motion_vector_stream(908);
    const auto publish_canted = [&](std::uint64_t stream, const View& v, bool periphery,
                                    std::array<float, 3> pos, std::array<float, 3> right_axis) {
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
            xrfg::DlssMotionVectorPublication p{};
            p.stream = stream;
            p.output = periphery ? periphery_output.Get() : inset_output.Get();
            p.motion_vectors = periphery ? periphery_motion.Get() : inset_motion.Get();
            p.output_width = p.output_height = periphery ? 96 : 64;
            p.motion_width = p.motion_height = periphery ? 48 : 32;
            p.producer_queue = fixture.queue(); p.producer_command_list = list;
            p.resource_state = D3D12_RESOURCE_STATE_COMMON;
            p.camera_view_to_clip = projection(v.left, v.right, v.up, v.down);
            p.camera_position = pos;
            p.camera_right = right_axis;
            p.camera_up = {0.0F, 1.0F, 0.0F};
            p.camera_forward = {0.0F, 0.0F, 1.0F};
            p.camera_data_valid = p.camera_matrices_valid = true;
            require(xrfg::publish_dlss_motion_vectors(p) != nullptr, "canted foveated publication failed");
        });
        return xrfg::dlss_motion_vector_publications();
    };
    publish_canted(909, periphery_a, true, {1000000.0625F, 5000.0F, 2000000.0F}, {0.866F, 0.0F, -0.5F});
    const auto canted_both = publish_canted(910, periphery_a, true, {1000000.0F, 5000.0F, 2000000.0F}, {0.866F, 0.0F, 0.5F});
    const auto canted = xrfg::resolve_view_placed_dlss_guides(fixture.queue(), symmetric_eyes, {canted_both, canted_both});
    require(canted[0] && canted[1] && canted[0]->eyes[0]->stream == 910 && canted[1]->eyes[0]->stream == 909,
        "large-world canted symmetric peripheries were not separated cleanly");
    xrfg::retire_dlss_motion_vector_stream(909);
    xrfg::retire_dlss_motion_vector_stream(910);
    // MSFS 2024 foveated frame overlap: Frame N+1's Left eye starts publishing
    // before Frame N's xrEndFrame resolves guides. Even when camera positions
    // are inverted (would swap under !by_release), group[index] must classify
    // Left by its Frame-N previous publication and keep by_release active
    // without pulling Frame N-1's Right periphery into eye 0.
    View bad_left = periphery_a; bad_left.x = 0.05F;   // deliberately inverted X
    View bad_right = periphery_a; bad_right.x = -0.05F;
    View sym_inset_l{-0.35F, 0.35F, 0.35F, -0.35F, 0.05F};
    View sym_inset_r{-0.35F, 0.35F, 0.35F, -0.35F, -0.05F};
    // Frame N-1
    publish(911, bad_left, true);
    publish(913, sym_inset_l, false);
    publish(912, bad_right, true);
    publish(914, sym_inset_r, false);
    // Frame N: Left (911, 913) before rel0; Right (912, 914) between rel0 and rel1
    publish(911, bad_left, true);
    const auto rel0 = publish(913, sym_inset_l, false);
    publish(912, bad_right, true);
    const auto rel1 = publish(914, sym_inset_r, false);
    // Frame N+1 Left already published before Frame N's xrEndFrame
    publish(911, bad_left, true);
    publish(913, sym_inset_l, false);
    const auto overlapped = xrfg::resolve_view_placed_dlss_guides(fixture.queue(), symmetric_eyes, {rel0, rel1});
    require(overlapped[0] && overlapped[1] &&
            overlapped[0]->eyes[0]->stream == 911 && overlapped[0]->eyes[0]->serial == 2 &&
            overlapped[1]->eyes[0]->stream == 912 && overlapped[1]->eyes[0]->serial == 2 &&
            overlapped[0]->eyes[0]->foveated_inset && overlapped[0]->eyes[0]->foveated_inset->stream == 913 &&
            overlapped[0]->eyes[0]->foveated_inset->serial == 2 &&
            overlapped[1]->eyes[0]->foveated_inset && overlapped[1]->eyes[0]->foveated_inset->stream == 914 &&
            overlapped[1]->eyes[0]->foveated_inset->serial == 2,
        "overlapping Frame N+1 dropped out of by_release or mixed up foveated left/right guides");
    for (const auto stream : {911ULL, 912ULL, 913ULL, 914ULL})
        xrfg::retire_dlss_motion_vector_stream(stream);
    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::retire_disabled_dlss_motion_vector_resources();
    std::cout << "Foveated guides placed by their cameras: field from projection, periphery per eye, release bound, insets refused, camera side, canted/overlap PASS\n";
}

// Cheeky Foveated DLSS without Streamline: no camera on any stream. Each
// eye's periphery is its view enlarged (the shape to 1%, at most three times
// smaller); the insets are not. Both eyes or neither; the first evaluated is
// the left unless the motion inputs sit apart.
void test_enlarged_dlss_guides(D3D12WarpFixture& fixture) {
    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::retire_disabled_dlss_motion_vector_resources();
    xrfg::configure_dlss_motion_vector_tracking(true);
    const auto texture = [&](UINT width, UINT height) {
        auto description = stereo_texture_description(width, height);
        description.DepthOrArraySize = 1;
        description.Flags = D3D12_RESOURCE_FLAG_NONE;
        const auto properties = heap_properties(D3D12_HEAP_TYPE_DEFAULT);
        ComPtr<ID3D12Resource> resource;
        require_hresult(fixture.device()->CreateCommittedResource(&properties,
            D3D12_HEAP_FLAG_NONE, &description, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(&resource)), "enlarged guide texture");
        return resource;
    };
    // Eyes 200 x 220 side by side; peripheries 100 x 110 (the shape, half the
    // size), insets 64 x 64 (neither the shape nor within three times).
    const auto periphery_a = texture(100, 110), periphery_b = texture(100, 110);
    const auto inset_a = texture(64, 64), inset_b = texture(64, 64);
    const auto motion = texture(96, 48);
    const auto publish = [&](std::uint64_t stream, ID3D12Resource* output, UINT width, UINT height,
                             UINT motion_x = 0) {
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
            xrfg::DlssMotionVectorPublication p{};
            p.stream = stream;
            p.output = output;
            p.motion_vectors = motion.Get();
            p.output_width = width; p.output_height = height;
            p.motion_x = motion_x; p.motion_width = 48; p.motion_height = 48;
            p.producer_queue = fixture.queue(); p.producer_command_list = list;
            p.resource_state = D3D12_RESOURCE_STATE_COMMON;
            require(xrfg::publish_dlss_motion_vectors(p) != nullptr, "enlarged publication failed");
        });
        return xrfg::dlss_motion_vector_publications();
    };
    const std::array<xrfg::DlssEyeView, 2> eyes{
        xrfg::DlssEyeView{-1.0F, 1.0F, 1.0F, -1.0F, 0, 0, 200, 220},
        xrfg::DlssEyeView{-1.0F, 1.0F, 1.0F, -1.0F, 200, 0, 200, 220}};
    std::uint64_t release{};
    for (int frame = 0; frame < 2; ++frame) {
        publish(911, inset_a.Get(), 64, 64);
        publish(912, periphery_a.Get(), 100, 110);
        publish(913, periphery_b.Get(), 100, 110);
        release = publish(914, inset_b.Get(), 64, 64);
    }
    const auto enlarged = xrfg::resolve_enlarged_dlss_guides(fixture.queue(), eyes, release);
    require(enlarged[0] && enlarged[1] && enlarged[0]->eyes[0] && enlarged[1]->eyes[0] &&
            enlarged[0]->eyes[0]->stream == 912 && enlarged[1]->eyes[0]->stream == 913,
        "the peripheries were not taken in evaluation order, or the insets were");
    const auto& left = *enlarged[0]->eyes[0];
    const auto& right = *enlarged[1]->eyes[0];
    require(left.placed && left.output_x == 0 && left.output_y == 0 && left.output_width == 200 &&
            left.output_height == 220 && right.placed && right.output_x == 200 && right.output_width == 200 &&
            left.placed_motion_rect == std::array<float, 4>{0.0F, 0.0F, 48.0F, 48.0F} &&
            xrfg::guide_motion_rect(left) == left.placed_motion_rect,
        "a periphery was not placed over its eye's half with all of its vectors");
    require(left.serial == 2 && right.serial == 2, "the newest evaluation by the release was not taken");
    const auto earlier = xrfg::resolve_enlarged_dlss_guides(fixture.queue(), eyes, release - 4);
    require(earlier[0] && earlier[0]->eyes[0]->serial == 1, "a release did not bound the evaluation taken");
    // A third enlarging stream is a guess: nothing.
    const auto third = publish(915, periphery_a.Get(), 100, 110);
    const auto guess = xrfg::resolve_enlarged_dlss_guides(fixture.queue(), eyes, third);
    require(!guess[0] && !guess[1], "three enlarging streams were paired");
    xrfg::retire_dlss_motion_vector_stream(915);
    // One periphery alone: neither eye.
    xrfg::retire_dlss_motion_vector_stream(913);
    const auto alone = publish(912, periphery_a.Get(), 100, 110);
    const auto single = xrfg::resolve_enlarged_dlss_guides(fixture.queue(), eyes, alone);
    require(!single[0] && !single[1], "a single periphery was placed");
    // Motion inputs apart decide the eyes, not the evaluation order.
    for (const auto stream : {911ULL, 912ULL, 914ULL}) xrfg::retire_dlss_motion_vector_stream(stream);
    publish(921, periphery_a.Get(), 100, 110, 48);
    const auto apart = publish(922, periphery_b.Get(), 100, 110, 0);
    const auto sided = xrfg::resolve_enlarged_dlss_guides(fixture.queue(), eyes, apart);
    require(sided[0] && sided[1] && sided[0]->eyes[0]->stream == 922 && sided[1]->eyes[0]->stream == 921,
        "the motion inputs' positions did not decide the eyes");
    // A stream the game stopped evaluating keeps its last frame; after enough
    // other publications it is no longer recent, and the pair is gone.
    for (int n = 0; n < 40; ++n) publish(923, inset_a.Get(), 64, 64);
    const auto stale = xrfg::resolve_enlarged_dlss_guides(fixture.queue(), eyes, xrfg::dlss_motion_vector_publications());
    require(!stale[0] && !stale[1], "stale peripheries were still paired");
    for (const auto stream : {921ULL, 922ULL, 923ULL}) xrfg::retire_dlss_motion_vector_stream(stream);
    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::retire_disabled_dlss_motion_vector_resources();
    std::cout << "Enlarged guides: peripheries over both eyes, insets refused, release bound, third refused, single refused, input side, stale refused PASS\n";
}

// DI2/Pimax: DLSS rounds a 3798-wide eye to 3800, while XR packs two
// unpadded eyes. Small textures exercise the same crop at visible precision.
void test_aligned_packed_dlss_guides(D3D12WarpFixture& fixture) {
    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::retire_disabled_dlss_motion_vector_resources();
    xrfg::configure_dlss_motion_vector_tracking(true);
    const auto texture = [&](UINT width, UINT height) {
        auto d = stereo_texture_description(width, height);
        d.DepthOrArraySize = 1; d.Flags = D3D12_RESOURCE_FLAG_NONE;
        auto h = heap_properties(D3D12_HEAP_TYPE_DEFAULT);
        ComPtr<ID3D12Resource> r;
        require_hresult(fixture.device()->CreateCommittedResource(&h, D3D12_HEAP_FLAG_NONE,
            &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r)), "aligned guide texture");
        return r;
    };
    const auto left = texture(64, 48), right = texture(64, 48), motion = texture(32, 24);
    const auto publish = [&](unsigned stream, ID3D12Resource* output) {
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
            xrfg::DlssMotionVectorPublication p{};
            p.stream = stream; p.output = output; p.motion_vectors = motion.Get();
            p.output_width = 64; p.output_height = 48; p.motion_width = 32; p.motion_height = 24;
            p.producer_queue = fixture.queue(); p.producer_command_list = list;
            p.resource_state = D3D12_RESOURCE_STATE_COMMON;
            require(bool(xrfg::publish_dlss_motion_vectors(p)), "aligned publication");
        });
    };
    publish(931, left.Get()); publish(932, right.Get());
    const auto resolve = [&](unsigned w, unsigned h) {
        const auto xr = texture(w, h);
        return xrfg::resolve_dlss_motion_vectors(xr.Get(), fixture.queue());
    };
    for (const auto dimensions : {std::array<unsigned, 2>{62, 48}, {64, 46}, {61, 45}, {63, 47}}) {
        const auto set = resolve(dimensions[0] * 2, dimensions[1]);
        require(set && set->eye_count == 2 && set->eyes[0] && set->eyes[1], "aligned pair missing");
        for (unsigned eye = 0; eye < 2; ++eye) {
            const auto& f = *set->eyes[eye];
            const auto rect = xrfg::guide_motion_rect(f);
            require(f.alignment_cropped && f.placed && f.stream == 931 + eye &&
                f.output_x == dimensions[0] * eye && f.output_width == dimensions[0] &&
                f.output_height == dimensions[1] && rect[0] == 0 && rect[1] == 0 &&
                std::abs(rect[2] - dimensions[0] / 2.F) < .001F &&
                std::abs(rect[3] - dimensions[1] / 2.F) < .001F,
                "padded guide stretched, misordered or mapped across the eye seam");
        }
    }
    const auto exact = resolve(128, 48);
    require(exact && !exact->eyes[0]->placed && !exact->eyes[0]->alignment_cropped,
        "exact-size guide path changed");
    require(!resolve(120, 48) && !resolve(124, 44) && !resolve(126, 49) && !resolve(125, 48),
        "unrelated size or odd packed width admitted as padding");
    require(!resolve(62, 48), "mono/UI image admitted as a padded stereo pair");
    publish(932, right.Get()); publish(931, left.Get());
    const auto reordered = resolve(124, 48);
    require(reordered && reordered->eyes[0]->stream == 931 && reordered->eyes[1]->stream == 932,
        "padded eye identity followed current evaluation order");
    publish(933, right.Get());
    require(!resolve(124, 48), "ambiguous third padded stream admitted");
    xrfg::retire_dlss_motion_vector_stream(933);
    for (int i = 0; i < 10; ++i) publish(931, left.Get());
    require(!resolve(124, 48), "stale padded companion admitted");
    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::retire_disabled_dlss_motion_vector_resources();
    std::cout << "Padded packed guides: crop, eye seam/order, exact control, ambiguity and stale rejection PASS\n";
}

// Star Citizen: a swapchain per eye, two eye-sized streams, both evaluated
// before either eye is released. Hybrid's strict join has no stream to go by
// until a join teaches it one; FSR's stays refused.
void test_hybrid_eye_identity_from_order(D3D12WarpFixture& fixture) {
    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::retire_disabled_dlss_motion_vector_resources();
    xrfg::configure_dlss_motion_vector_tracking(true);
    const auto texture = [&]() {
        auto description = stereo_texture_description(64, 32);
        description.DepthOrArraySize = 1;
        description.Flags = D3D12_RESOURCE_FLAG_NONE;
        const auto properties = heap_properties(D3D12_HEAP_TYPE_DEFAULT);
        ComPtr<ID3D12Resource> resource;
        require_hresult(fixture.device()->CreateCommittedResource(&properties,
            D3D12_HEAP_FLAG_NONE, &description, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(&resource)), "eye identity texture");
        return resource;
    };
    const auto color = texture(), xr_color = texture(), motion = texture();
    const auto publish = [&](std::uint64_t stream) {
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
            xrfg::DlssMotionVectorPublication p{};
            p.stream = stream; p.output = color.Get(); p.motion_vectors = motion.Get();
            p.output_width = 64; p.output_height = 32;
            p.motion_width = 64; p.motion_height = 32;
            p.producer_queue = fixture.queue(); p.producer_command_list = list;
            p.resource_state = D3D12_RESOURCE_STATE_COMMON;
            require(xrfg::publish_dlss_motion_vectors(p) != nullptr, "eye identity publication failed");
        }, true);
        return xrfg::dlss_motion_vector_publications();
    };
    std::uint64_t release{};
    for (int frame = 0; frame < 3; ++frame) {
        publish(801);
        release = publish(802);
    }
    const auto resolve = [&](int eye, xrfg::DlssReleasedEyeIdentity identity) {
        return xrfg::resolve_dlss_motion_vectors(xr_color.Get(), fixture.queue(),
            eye, release, release, identity);
    };
    const auto stream_of = [](const auto& set) {
        return set && set->eyes[0] ? set->eyes[0]->stream : 0ULL;
    };
    // Nothing tells these two apart, so FSR's strict join takes the same
    // measured order as the other routes.
    require(stream_of(resolve(0, {true, 0, 0})) == 801 && stream_of(resolve(1, {true, 0, 0})) == 802,
        "strict FSR did not take the pair's order");
    xrfg::DlssReleasedEyeIdentity learning{true, 0, 0};
    learning.learn_from_order = true;
    const auto left = resolve(0, learning), right = resolve(1, learning);
    require(stream_of(left) == 801 && stream_of(right) == 802,
        "Hybrid with nothing learned did not take the streams in order");
    require(left->alternate && left->alternate->stream == 802 && left->resolved_eye == 0 &&
            right->alternate && right->alternate->stream == 801 && right->resolved_eye == 1,
        "an undecided pair's sets did not carry the other stream for the measurement");
    // 0.2 V546: too few measurements decide nothing, nor do votes without a
    // clear winner, nor measurements of too few pixels.
    for (int measurement = 0; measurement < 10; ++measurement) {
        xrfg::report_dlss_eye_order(0, 801, 802, 100, 900, 1200);
        xrfg::report_dlss_eye_order(1, 802, 801, 100, 900, 1200);
    }
    require(xrfg::dlss_eye_order_left(801, 802) == 0, "the eye order was decided on too few measurements");
    for (int measurement = 0; measurement < 40; ++measurement)
        xrfg::report_dlss_eye_order(0, 801, 802, 40000, 40000, 90000);
    require(xrfg::dlss_eye_order_left(801, 802) == 0, "the eye order was decided without a clear winner");
    for (int measurement = 0; measurement < 40; ++measurement)
        xrfg::report_dlss_eye_order(1, 802, 801, 0, 40, 40);
    require(xrfg::dlss_eye_order_left(801, 802) == 0, "measurements of too few pixels decided the eye order");
    // A clear majority decides: the second stream is the left eye's.
    for (int measurement = 0; measurement < 200 && xrfg::dlss_eye_order_left(801, 802) == 0; ++measurement) {
        xrfg::report_dlss_eye_order(0, 801, 802, 100, 3000, 3200);
        xrfg::report_dlss_eye_order(1, 802, 801, 100, 3000, 3200);
    }
    require(xrfg::dlss_eye_order_left(801, 802) == 802, "a clear majority did not decide the eye order");
    publish(801);
    release = publish(802);
    const auto left_decided = resolve(0, learning), right_decided = resolve(1, learning);
    require(stream_of(left_decided) == 802 && stream_of(right_decided) == 801,
        "the decided eye order did not replace the first-seen order");
    require(!left_decided->alternate && !right_decided->alternate,
        "a decided pair still carried the other stream for the measurement");
    require(stream_of(resolve(0, {true, 0, 0})) == 802 && stream_of(resolve(1, {true, 0, 0})) == 801,
        "strict FSR did not take the decided order");
    // 0.2 V548: the eye released first takes its own evaluation although it
    // was published between the two releases.
    const auto first_release = publish(801);
    const auto second_release = publish(802);
    const auto between = xrfg::resolve_dlss_motion_vectors(xr_color.Get(), fixture.queue(),
        1, first_release - 1, second_release, learning);
    require(between && between->eyes[0]->stream == 801 && between->eyes[0]->publication == first_release,
        "an eye took its stream's previous evaluation for one published between the releases");
    for (int measurement = 0; measurement < 100; ++measurement)
        xrfg::report_dlss_eye_order(0, 802, 801, 0, 5000, 5000);
    require(xrfg::dlss_eye_order_left(801, 802) == 802, "a decided eye order was reopened");
    // Toggling tracking off/on must clear decided eye_orders even before
    // deferred retirement runs.
    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::configure_dlss_motion_vector_tracking(true);
    require(xrfg::dlss_eye_order_left(801, 802) == 0,
        "re-enabling DLSS tracking did not clear stale eye_orders");
    for (int measurement = 0; measurement < 200 && xrfg::dlss_eye_order_left(801, 802) == 0; ++measurement) {
        xrfg::report_dlss_eye_order(0, 801, 802, 100, 3000, 3200);
        xrfg::report_dlss_eye_order(1, 802, 801, 100, 3000, 3200);
    }
    require(xrfg::dlss_eye_order_left(801, 802) == 802, "re-deciding eye order failed");
    xrfg::retire_dlss_motion_vector_stream(801);
    require(xrfg::dlss_eye_order_left(801, 802) == 0, "a retired stream's pair kept its eye order");
    xrfg::retire_dlss_motion_vector_stream(802);

    // Streamline camera eye-matching (MSFS 2024 non-foveated per-eye swapchains):
    // 1. Asymmetric OpenXR FOV matches Left/Right deterministically on Frame 1
    //    even with reversed first_publication, tied releases, and a stale swapped
    //    fsr_eye_identity.
    // 2. Symmetric OpenXR FOV (e.g. Bigscreen Beyond) enters `untold` pixel
    //    voting rather than locking a reversed first_publication forever.
    const auto make_projection = [](float l, float r, float u, float d) {
        std::array<float, 16> m{};
        m[0] = 2.0F / (r - l); m[5] = 2.0F / (u - d);
        m[8] = -(r + l) / (r - l); m[9] = -(u + d) / (u - d);
        m[11] = 1.0F; m[14] = 0.1F;
        return m;
    };
    const auto publish_cam = [&](std::uint64_t stream, float l, float r, float u, float d, float cam_x) {
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
            xrfg::DlssMotionVectorPublication p{};
            p.stream = stream; p.output = color.Get(); p.motion_vectors = motion.Get();
            p.output_width = 64; p.output_height = 32;
            p.motion_width = 64; p.motion_height = 32;
            p.producer_queue = fixture.queue(); p.producer_command_list = list;
            p.resource_state = D3D12_RESOURCE_STATE_COMMON;
            p.camera_view_to_clip = make_projection(l, r, u, d);
            p.camera_position = {cam_x, 0.0F, 0.0F};
            p.camera_right = {1.0F, 0.0F, 0.0F};
            p.camera_up = {0.0F, 1.0F, 0.0F};
            p.camera_forward = {0.0F, 0.0F, 1.0F};
            p.camera_data_valid = p.camera_matrices_valid = true;
            require(xrfg::publish_dlss_motion_vectors(p) != nullptr, "streamline eye publication failed");
        }, true);
        return xrfg::dlss_motion_vector_publications();
    };
    // Publish RIGHT (812) before LEFT (811) so first_publication is reversed.
    publish_cam(812, -0.8F, 1.2F, 1.0F, -1.0F, 0.03F);
    const auto asym_rel = publish_cam(811, -1.2F, 0.8F, 1.0F, -1.0F, -0.03F);
    xrfg::DlssReleasedEyeIdentity asym_id{true, 812, 1}; // deliberately wrong stale pin
    asym_id.learn_from_order = true;
    asym_id.has_eye_fovs = true;
    asym_id.eye_fov_tangents = {{{-1.2F, 0.8F, 1.0F, -1.0F}, {-0.8F, 1.2F, 1.0F, -1.0F}}};
    const auto asym_l = xrfg::resolve_dlss_motion_vectors(xr_color.Get(), fixture.queue(), 0, asym_rel, asym_rel, asym_id);
    const auto asym_r = xrfg::resolve_dlss_motion_vectors(xr_color.Get(), fixture.queue(), 1, asym_rel, asym_rel, asym_id);
    require(asym_l && asym_r && stream_of(asym_l) == 811 && stream_of(asym_r) == 812 &&
            asym_l->eye_identity_exact && asym_r->eye_identity_exact && !asym_l->alternate && !asym_r->alternate,
        "asymmetric OpenXR FOV did not override reversed first_publication or stale pin");
    xrfg::retire_dlss_motion_vector_stream(811);
    xrfg::retire_dlss_motion_vector_stream(812);

    // Symmetric FOV (Bigscreen Beyond): reversed first_publication enters untold
    // pixel-voting and corrects once votes decide.
    publish_cam(822, -1.0F, 1.0F, 1.0F, -1.0F, 0.03F);
    const auto sym_rel = publish_cam(821, -1.0F, 1.0F, 1.0F, -1.0F, -0.03F);
    xrfg::DlssReleasedEyeIdentity sym_id{true, 0, 0};
    sym_id.learn_from_order = true;
    sym_id.has_eye_fovs = true;
    sym_id.eye_fov_tangents = {{{-1.0F, 1.0F, 1.0F, -1.0F}, {-1.0F, 1.0F, 1.0F, -1.0F}}};
    const auto sym_l0 = xrfg::resolve_dlss_motion_vectors(xr_color.Get(), fixture.queue(), 0, sym_rel, sym_rel, sym_id);
    const auto sym_r0 = xrfg::resolve_dlss_motion_vectors(xr_color.Get(), fixture.queue(), 1, sym_rel, sym_rel, sym_id);
    require(sym_l0 && sym_r0 && sym_l0->alternate && sym_r0->alternate && !sym_l0->eye_identity_exact,
        "symmetric-FOV Streamline pair did not enter pixel-voting eye-order verification");
    for (int m = 0; m < 200 && xrfg::dlss_eye_order_left(821, 822) == 0; ++m) {
        xrfg::report_dlss_eye_order(0, 822, 821, 100, 3000, 3200);
        xrfg::report_dlss_eye_order(1, 821, 822, 100, 3000, 3200);
    }
    require(xrfg::dlss_eye_order_left(821, 822) == 821, "pixel voting did not identify symmetric Streamline left stream");
    const auto sym_l1 = xrfg::resolve_dlss_motion_vectors(xr_color.Get(), fixture.queue(), 0, sym_rel, sym_rel, sym_id);
    const auto sym_r1 = xrfg::resolve_dlss_motion_vectors(xr_color.Get(), fixture.queue(), 1, sym_rel, sym_rel, sym_id);
    require(stream_of(sym_l1) == 821 && stream_of(sym_r1) == 822 && !sym_l1->alternate && !sym_r1->alternate,
        "decided pixel-voting order did not flip symmetric Streamline eyes");
    xrfg::retire_dlss_motion_vector_stream(821);
    xrfg::retire_dlss_motion_vector_stream(822);
}

void test_release_bound_dlss_guides(D3D12WarpFixture& fixture) {
    using Mode = xrfg::D3D12FrameGenerationMode;
    require(xrfg::use_release_bound_game_guides(Mode::ofxr, true, false) &&
            xrfg::use_release_bound_game_guides(Mode::native_dlss, true, false) &&
            !xrfg::use_release_bound_game_guides(Mode::fsr3, true, false) &&
            !xrfg::use_release_bound_game_guides(Mode::ofxr, false, false) &&
            !xrfg::use_release_bound_game_guides(Mode::ofxr, true, true),
        "R15 changed the owner's FSR/OFA/AFW scope");
    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::retire_disabled_dlss_motion_vector_resources();
    xrfg::configure_dlss_motion_vector_tracking(true);
    const auto texture = [&](UINT width) {
        auto description = stereo_texture_description(width, 32);
        description.DepthOrArraySize = 1;
        description.Flags = D3D12_RESOURCE_FLAG_NONE;
        const auto properties = heap_properties(D3D12_HEAP_TYPE_DEFAULT);
        ComPtr<ID3D12Resource> resource;
        require_hresult(fixture.device()->CreateCommittedResource(&properties,
            D3D12_HEAP_FLAG_NONE, &description, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(&resource)), "R15 texture");
        return resource;
    };
    const auto color = texture(64), xr_color = texture(64), motion = texture(64);
    const auto spectator = texture(128);
    ComPtr<ID3D12GraphicsCommandList> recorded;
    const auto publish = [&](std::uint64_t stream, ID3D12Resource* output,
                             bool submit_receipt = true, bool reset = false) {
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
            recorded = list;
            xrfg::DlssMotionVectorPublication p{};
            p.stream = stream; p.output = output; p.motion_vectors = motion.Get();
            p.output_width = static_cast<UINT>(output->GetDesc().Width); p.output_height = 32;
            p.motion_width = 64; p.motion_height = 32;
            p.producer_queue = fixture.queue(); p.producer_command_list = list;
            p.resource_state = D3D12_RESOURCE_STATE_COMMON; p.reset = reset;
            require(xrfg::publish_dlss_motion_vectors(p) != nullptr, "R15 publication failed");
        },false); // this helper owns the deliberate submit_receipt counterfactual
        if (submit_receipt) {
            ID3D12CommandList* lists[] = {recorded.Get()};
            xrfg::report_dlss_motion_vector_submission(fixture.queue(), 1, lists);
        }
        return xrfg::dlss_motion_vector_publications();
    };
    const auto resolve = [&](int eye, std::uint64_t release, std::uint64_t other,
                             ID3D12CommandQueue* queue = nullptr) {
        return xrfg::resolve_dlss_motion_vectors(xr_color.Get(), queue ? queue : fixture.queue(),
                                                eye, release, other);
    };
    publish(755, color.Get()); // same-size stream retained from start-up
    publish(744, spectator.Get());
    publish(733, color.Get()); // capture begins on the RIGHT eye, serial 1
    std::uint64_t left_release{}, right_release{};
    for (int frame = 0; frame < 3; ++frame) {
        left_release = publish(733, color.Get());
        right_release = publish(733, color.Get());
    }
    const auto left = resolve(0, left_release, right_release);
    const auto right = resolve(1, right_release, left_release);
    require(left && right && left->eyes[0]->stream == 733 && right->eyes[0]->stream == 733 &&
            left->eyes[0]->serial == 6 && right->eyes[0]->serial == 7 &&
            left->eyes[0]->previous_serial == 4 && right->eyes[0]->previous_serial == 5 &&
            left->eyes[0]->publication <= left_release && right->eyes[0]->publication <= right_release,
        "R15 right-first shared stream did not follow each color release");
    const auto strict_left = xrfg::resolve_dlss_motion_vectors(xr_color.Get(), fixture.queue(),
        0, left_release, right_release, {true, 733, left->eyes[0]->epoch});
    require(strict_left && !strict_left->eyes[0]->bridge &&
            strict_left->eyes[0]->motion_vectors.Get() == left->eyes[0]->motion_vectors.Get() &&
            strict_left->eyes[0]->previous_serial == left->eyes[0]->previous_serial,
        "R22 changed strict FSR guide identity, previous serial or motion snapshot");
    xrfg::DlssReleasedEyeIdentity hybrid_identity{true, 733, left->eyes[0]->epoch};
    hybrid_identity.learn_from_order = true;
    const auto hybrid_left = xrfg::resolve_dlss_motion_vectors(xr_color.Get(), fixture.queue(),
        0, left_release, right_release, hybrid_identity);
    require(hybrid_left && hybrid_left->eyes[0] &&
            hybrid_left->eyes[0]->bridge && hybrid_left->eyes[0]->bridge->serial == 5 &&
            hybrid_left->eyes[0]->previous_serial == 4,
        "Hybrid strict-identity shared stream did not retain opposite-eye bridge for guide composition");
    // The default resolver remains the V455 odd/even behavior, including its
    // refusal of this half-updated pair; this is what the FSR route still uses.
    require(!xrfg::resolve_dlss_motion_vectors(xr_color.Get(), fixture.queue(), 0),
        "R15 altered the legacy FSR resolver");
    publish(733, color.Get()); publish(733, color.Get());
    const auto both = xrfg::dlss_motion_vector_publications();
    const auto first = resolve(0, both, both), second = resolve(1, both, both);
    require(first && second && first->eyes[0]->serial == 8 && second->eyes[0]->serial == 9,
        "R15 both evaluated before releases did not use left-first evaluation order");
    require(first->eyes[0]->bridge && first->eyes[0]->bridge->serial == 7 &&
            second->eyes[0]->bridge && second->eyes[0]->bridge->serial == 8 &&
            !first->eyes[0]->bridge->bridge,
        "R22 shared stream did not retain each eye's preceding opposite-eye evaluation");
    require(!resolve(0, left_release > 10 ? left_release - 10 : 1, right_release > 10 ? right_release - 10 : 1),
        "R15 borrowed a newer guide for an evicted release");
    publish(733, color.Get(), true, true);
    const auto after_reset = xrfg::dlss_motion_vector_publications();
    require(!resolve(0, after_reset, after_reset), "R15 borrowed an opposite-eye guide across reset");
    xrfg::retire_dlss_motion_vector_stream(733);
    xrfg::retire_dlss_motion_vector_stream(744);
    xrfg::retire_dlss_motion_vector_stream(755);

    // Separate streams with identical input rectangles: first discovery is
    // right-first. Release order, rather than that discovery order, wins.
    for (int frame = 0; frame < 2; ++frame) {
        right_release = publish(722, color.Get());
        left_release = publish(711, color.Get());
    }
    const auto separate_left = resolve(0, left_release, right_release);
    const auto separate_right = resolve(1, right_release, left_release);
    require(separate_left && separate_right && separate_left->eyes[0]->stream == 711 &&
            separate_right->eyes[0]->stream == 722,
        "R15 separate streams followed discovery order rather than the releases");
    const auto legacy_left = xrfg::resolve_dlss_motion_vectors(xr_color.Get(), fixture.queue(), 0);
    require(legacy_left && legacy_left->eyes[0]->stream == 722,
        "R15 changed FSR's legacy separate-stream ordering");
    // Both releases follow both evaluations: preserve upstream stereo ordering.
    const auto equal_release = xrfg::dlss_motion_vector_publications();
    require(resolve(0, equal_release, equal_release)->eyes[0]->stream == 722 &&
            resolve(1, equal_release, equal_release)->eyes[0]->stream == 711,
        "R15 changed the known both-evaluated-before-release ordering");
    publish(766, color.Get());
    const auto ambiguous = xrfg::dlss_motion_vector_publications();
    require(!resolve(0, ambiguous, ambiguous), "R15 guessed among three active same-size streams");
    xrfg::retire_dlss_motion_vector_stream(711);
    xrfg::retire_dlss_motion_vector_stream(722);
    xrfg::retire_dlss_motion_vector_stream(766);

    // No Man's Sky: one evaluation per frame for both eyes side by side, each
    // eye in the matching half of an image the evaluation's size. Both eyes
    // take the frame's evaluation, chained to the previous frame's; without
    // both_eyes the shared-stream rule gave the left eye the previous frame's
    // and left every pair's serials unchained (DLSS-G skip 1, detail 5).
    // Each takes its half of the vectors, its output on its view's half.
    const xrfg::DlssReleasedEyeIdentity both_eyes{false, 0, 0, true, 0};
    const xrfg::DlssReleasedEyeIdentity both_eyes_right{false, 0, 0, true, 1};
    std::uint64_t both_previous{};
    for (int frame = 0; frame < 3; ++frame) {
        const auto release = publish(799, color.Get());
        const auto both_left = xrfg::resolve_dlss_motion_vectors(xr_color.Get(), fixture.queue(),
            0, release, release, both_eyes);
        const auto both_right = xrfg::resolve_dlss_motion_vectors(xr_color.Get(), fixture.queue(),
            1, release, release, both_eyes_right);
        require(both_left && both_right && both_left->eyes[0]->publication == release &&
                both_right->eyes[0]->publication == release &&
                both_left->eyes[0]->previous_serial + 1 == both_left->eyes[0]->serial &&
                (!both_previous || both_left->eyes[0]->previous_serial == both_previous),
            "a both-eyes evaluation did not go to both eyes, chained frame to frame");
        const auto& l = *both_left->eyes[0];
        const auto& r = *both_right->eyes[0];
        require(l.motion_x == 0 && l.motion_width == 32 && r.motion_x == 32 && r.motion_width == 32 &&
                l.output_x == 0 && l.output_width == 32 && r.output_x == 32 && r.output_width == 32,
            "a both-eyes evaluation did not give each eye its own half");
        both_previous = both_left->eyes[0]->serial;
    }
    const auto alternating = resolve(0, xrfg::dlss_motion_vector_publications(),
        xrfg::dlss_motion_vector_publications());
    require(alternating && alternating->eyes[0]->serial + 1 == both_previous,
        "without both_eyes one shared stream no longer gave the left eye the earlier evaluation");
    xrfg::retire_dlss_motion_vector_stream(799);

    // Per-eye double-wide swapchains (each projecting one horizontal half,
    // both_eyes=true) with two half-width DLSS streams (e.g. OpenComposite
    // Fallout 4 VR + PureDark DLSS): each swapchain takes only its own eye
    // placed on its half (eye_count == 1), while a single double-wide
    // swapchain without both_eyes still receives both eyes (eye_count == 2).
    const auto half_color = texture(32);
    const auto publish_half = [&](std::uint64_t stream, UINT motion_x) {
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
            recorded = list;
            xrfg::DlssMotionVectorPublication p{};
            p.stream = stream; p.output = half_color.Get(); p.motion_vectors = motion.Get();
            p.output_width = 32; p.output_height = 32;
            p.motion_x = motion_x; p.motion_width = 32; p.motion_height = 32;
            p.producer_queue = fixture.queue(); p.producer_command_list = list;
            p.resource_state = D3D12_RESOURCE_STATE_COMMON;
            require(xrfg::publish_dlss_motion_vectors(p) != nullptr, "packed half-view publication failed");
        }, false);
        ID3D12CommandList* lists[] = {recorded.Get()};
        xrfg::report_dlss_motion_vector_submission(fixture.queue(), 1, lists);
        return xrfg::dlss_motion_vector_publications();
    };
    publish_half(801, 0);
    const auto half_release = publish_half(802, 32);
    const auto half_left = xrfg::resolve_dlss_motion_vectors(xr_color.Get(), fixture.queue(),
        0, half_release, half_release, both_eyes);
    const auto half_right = xrfg::resolve_dlss_motion_vectors(xr_color.Get(), fixture.queue(),
        1, half_release, half_release, both_eyes_right);
    require(half_left && half_right && half_left->eye_count == 1 && half_right->eye_count == 1 &&
            half_left->eyes[0] && half_right->eyes[0] &&
            half_left->eyes[0]->stream == 801 && half_right->eyes[0]->stream == 802 &&
            half_left->eyes[0]->output_x == 0 && half_left->eyes[0]->output_width == 32 &&
            half_right->eyes[0]->output_x == 32 && half_right->eyes[0]->output_width == 32 &&
            half_left->eyes[0]->motion_x == 0 && half_right->eyes[0]->motion_x == 32,
        "per-eye double-wide swapchain did not select its own half-width DLSS eye");
    const auto packed_both = xrfg::resolve_dlss_motion_vectors(xr_color.Get(), fixture.queue(), -1);
    require(packed_both && packed_both->eye_count == 2 &&
            packed_both->eyes[0] && packed_both->eyes[1] &&
            packed_both->eyes[0]->stream == 801 && packed_both->eyes[0]->output_x == 0 &&
            packed_both->eyes[1]->stream == 802 && packed_both->eyes[1]->output_x == 32,
        "single double-wide swapchain lost 2-eye packed stereo resolution");
    xrfg::retire_dlss_motion_vector_stream(801);
    xrfg::retire_dlss_motion_vector_stream(802);

    // PureDark FixedFoveatedUpscaling (Fallout 4 VR): two foveated DLSS streams
    // (sX=0.8, sY=0.7, oX=0.02, oY=0.04) reading cropped boxes out of a full
    // double-wide (2*W_eye x H_eye) DRS motion/depth buffer. Recover the exact
    // full-eye (R_eye x R_h) motion and depth rects for both per-eye half-view
    // swapchains and a single double-wide swapchain.
    const auto make_tex = [&](UINT width, UINT height, DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM) {
        auto desc = stereo_texture_description(width, height);
        desc.Format = format;
        desc.DepthOrArraySize = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        const auto properties = heap_properties(D3D12_HEAP_TYPE_DEFAULT);
        ComPtr<ID3D12Resource> resource;
        require_hresult(fixture.device()->CreateCommittedResource(&properties,
            D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(&resource)), "foveated packed texture");
        return resource;
    };
    // W_eye=400, H_eye=300 (double-wide 800x300), R_eye=268, R_h=200
    // sX=0.8 -> out_w=320, mv_w=214; sY=0.7 -> out_h=210, mv_h=140
    // oX=0.02 -> baseX_L = int((268-214)*0.5 + 268*0.02) = 32
    //            baseX_R = int(268 + (268-214)*0.5 - 268*0.02) = 289
    // oY=0.04 -> baseY   = int((200-140)/2 + 200*0.04) = 38
    const auto fov_xr = make_tex(800, 300);
    const auto fov_mv = make_tex(800, 300, DXGI_FORMAT_R16G16_FLOAT);
    const auto fov_depth = make_tex(800, 300, DXGI_FORMAT_R32_FLOAT);
    const auto fov_out = make_tex(320, 210);
    const auto publish_fov = [&](std::uint64_t stream, UINT mx, UINT my, UINT mw, UINT mh,
                                 UINT ow, UINT oh, ID3D12Resource* out_res,
                                 ID3D12Resource* mv_res, float sx, float sy) {
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
            recorded = list;
            xrfg::DlssMotionVectorPublication p{};
            p.stream = stream; p.output = out_res; p.motion_vectors = mv_res; p.depth = fov_depth.Get();
            p.output_width = ow; p.output_height = oh;
            p.motion_x = mx; p.motion_y = my; p.motion_width = mw; p.motion_height = mh;
            p.depth_x = mx; p.depth_y = my; p.depth_width = mw; p.depth_height = mh;
            p.scale_x = sx; p.scale_y = sy; p.frame_time_delta_ms = 16.6667F;
            p.producer_queue = fixture.queue(); p.producer_command_list = list;
            p.resource_state = D3D12_RESOURCE_STATE_COMMON;
            require(xrfg::publish_dlss_motion_vectors(p) != nullptr, "foveated packed publication failed");
        }, false);
        ID3D12CommandList* lists[] = {recorded.Get()};
        xrfg::report_dlss_motion_vector_submission(fixture.queue(), 1, lists);
        return xrfg::dlss_motion_vector_publications();
    };
    publish_fov(811, 32, 38, 214, 140, 320, 210, fov_out.Get(), fov_mv.Get(), 268.0F, 200.0F);
    const auto fov_rel = publish_fov(812, 289, 38, 214, 140, 320, 210, fov_out.Get(), fov_mv.Get(), 268.0F, 200.0F);
    const auto fov_left = xrfg::resolve_dlss_motion_vectors(fov_xr.Get(), fixture.queue(),
        0, fov_rel, fov_rel, both_eyes);
    const auto fov_right = xrfg::resolve_dlss_motion_vectors(fov_xr.Get(), fixture.queue(),
        1, fov_rel, fov_rel, both_eyes_right);
    require(fov_left && fov_right && fov_left->eye_count == 1 && fov_right->eye_count == 1 &&
            fov_left->eyes[0] && fov_right->eyes[0] &&
            fov_left->eyes[0]->stream == 811 && fov_right->eyes[0]->stream == 812 &&
            fov_left->eyes[0]->output_x == 0 && fov_left->eyes[0]->output_width == 400 &&
            fov_left->eyes[0]->output_height == 300 &&
            fov_right->eyes[0]->output_x == 400 && fov_right->eyes[0]->output_width == 400 &&
            fov_right->eyes[0]->output_height == 300 &&
            fov_left->eyes[0]->motion_x == 0 && fov_left->eyes[0]->motion_y == 0 &&
            fov_left->eyes[0]->motion_width == 268 && fov_left->eyes[0]->motion_height == 200 &&
            fov_right->eyes[0]->motion_x == 268 && fov_right->eyes[0]->motion_y == 0 &&
            fov_right->eyes[0]->motion_width == 268 && fov_right->eyes[0]->motion_height == 200 &&
            fov_left->eyes[0]->depth_x == 0 && fov_left->eyes[0]->depth_y == 0 &&
            fov_left->eyes[0]->depth_width == 268 && fov_left->eyes[0]->depth_height == 200 &&
            fov_right->eyes[0]->depth_x == 268 && fov_right->eyes[0]->depth_y == 0 &&
            fov_right->eyes[0]->depth_width == 268 && fov_right->eyes[0]->depth_height == 200,
        "foveated packed DRS streams did not recover exact full-eye motion and depth rects");
    const auto fov_both = xrfg::resolve_dlss_motion_vectors(fov_xr.Get(), fixture.queue(), -1);
    require(fov_both && fov_both->eye_count == 2 &&
            fov_both->eyes[0] && fov_both->eyes[1] &&
            fov_both->eyes[0]->output_x == 0 && fov_both->eyes[0]->motion_x == 0 &&
            fov_both->eyes[1]->output_x == 400 && fov_both->eyes[1]->motion_x == 268,
        "foveated packed DRS streams failed on single double-wide swapchain");
    xrfg::retire_dlss_motion_vector_stream(811);
    xrfg::retire_dlss_motion_vector_stream(812);
    // Negative check: non-double-wide motion texture (e.g. Cheeky periphery pass)
    // must NOT be expanded by foveated packed DRS recovery.
    const auto small_mv = make_tex(428, 140, DXGI_FORMAT_R16G16_FLOAT);
    publish_fov(813, 0, 0, 214, 140, 320, 210, fov_out.Get(), small_mv.Get(), 214.0F, 140.0F);
    const auto small_rel = publish_fov(814, 214, 0, 214, 140, 320, 210, fov_out.Get(), small_mv.Get(), 214.0F, 140.0F);
    require(!xrfg::resolve_dlss_motion_vectors(fov_xr.Get(), fixture.queue(), 0, small_rel, small_rel, both_eyes),
        "non-double-wide motion texture falsely matched foveated packed DRS recovery");
    xrfg::retire_dlss_motion_vector_stream(813);
    xrfg::retire_dlss_motion_vector_stream(814);

    // Skyrim VR single-eye swapchain (400x300 per eye) + double-wide (800x300)
    // motion and depth textures, with SkyrimUpscalerVR sX=1.0, sY=0.99, oX=0.02
    // and pre-expanded full-eye depth (400x300 at 0 and 400). Motion expands to
    // full DRS (268x200 at 0 and 268) while Skyrim's full-eye depth stays intact.
    const auto skyrim_eye_xr = make_tex(400, 300);
    const auto skyrim_out_99 = make_tex(400, 297);
    const auto publish_skyrim = [&](std::uint64_t stream, UINT mx, UINT my, UINT mw, UINT mh,
                                    UINT dx, UINT dy, UINT dw, UINT dh,
                                    UINT ow, UINT oh, ID3D12Resource* out_res,
                                    float sx, float sy) {
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
            recorded = list;
            xrfg::DlssMotionVectorPublication p{};
            p.stream = stream; p.output = out_res; p.motion_vectors = fov_mv.Get(); p.depth = fov_depth.Get();
            p.output_width = ow; p.output_height = oh;
            p.motion_x = mx; p.motion_y = my; p.motion_width = mw; p.motion_height = mh;
            p.depth_x = dx; p.depth_y = dy; p.depth_width = dw; p.depth_height = dh;
            p.scale_x = sx; p.scale_y = sy; p.frame_time_delta_ms = 16.6667F;
            p.producer_queue = fixture.queue(); p.producer_command_list = list;
            p.resource_state = D3D12_RESOURCE_STATE_COMMON;
            require(xrfg::publish_dlss_motion_vectors(p) != nullptr, "skyrim foveated publication failed");
        }, false);
        ID3D12CommandList* lists[] = {recorded.Get()};
        xrfg::report_dlss_motion_vector_submission(fixture.queue(), 1, lists);
        return xrfg::dlss_motion_vector_publications();
    };
    // sX=1.0, sY=0.99, oX=0.02: left mx=5, right mx=263 (268-5), mw=268, mh=198
    publish_skyrim(815, 5, 1, 268, 198, 0, 0, 400, 300, 400, 297, skyrim_out_99.Get(), 268.0F, 200.0F);
    const auto sky_rel = publish_skyrim(816, 263, 1, 268, 198, 400, 0, 400, 300, 400, 297, skyrim_out_99.Get(), 268.0F, 200.0F);
    const auto sky_left = xrfg::resolve_dlss_motion_vectors(skyrim_eye_xr.Get(), fixture.queue(), 0, sky_rel, sky_rel);
    const auto sky_right = xrfg::resolve_dlss_motion_vectors(skyrim_eye_xr.Get(), fixture.queue(), 1, sky_rel, sky_rel);
    require(sky_left && sky_right && sky_left->eye_count == 1 && sky_right->eye_count == 1 &&
            sky_left->foveated_packed_match && sky_right->foveated_packed_match &&
            sky_left->eyes[0] && sky_right->eyes[0] &&
            sky_left->eyes[0]->stream == 815 && sky_right->eyes[0]->stream == 816 &&
            sky_left->eyes[0]->output_x == 0 && sky_left->eyes[0]->output_width == 400 &&
            sky_left->eyes[0]->output_height == 300 &&
            sky_right->eyes[0]->output_x == 0 && sky_right->eyes[0]->output_width == 400 &&
            sky_right->eyes[0]->output_height == 300 &&
            sky_left->eyes[0]->motion_x == 0 && sky_left->eyes[0]->motion_y == 0 &&
            sky_left->eyes[0]->motion_width == 268 && sky_left->eyes[0]->motion_height == 200 &&
            sky_right->eyes[0]->motion_x == 268 && sky_right->eyes[0]->motion_y == 0 &&
            sky_right->eyes[0]->motion_width == 268 && sky_right->eyes[0]->motion_height == 200 &&
            sky_left->eyes[0]->depth_x == 0 && sky_left->eyes[0]->depth_y == 0 &&
            sky_left->eyes[0]->depth_width == 400 && sky_left->eyes[0]->depth_height == 300 &&
            sky_right->eyes[0]->depth_x == 400 && sky_right->eyes[0]->depth_y == 0 &&
            sky_right->eyes[0]->depth_width == 400 && sky_right->eyes[0]->depth_height == 300,
        "Skyrim VR single-eye foveated sY=0.99 streams did not preserve full-eye depth and expand DRS motion");
    // Unknown eye (-1, e.g. UI quad swapchain of same size) must NOT match single-eye foveated.
    require(!xrfg::resolve_dlss_motion_vectors(skyrim_eye_xr.Get(), fixture.queue(), -1),
        "unknown eye swapchain falsely matched single-eye foveated streams");
    xrfg::retire_dlss_motion_vector_stream(815);
    xrfg::retire_dlss_motion_vector_stream(816);

    // Single-eye swapchain with DRS-sized depth (e.g. Fallout 4 VR via SteamVR,
    // sX=0.8, sY=0.7): both motion and depth expand to full DRS (268x200).
    publish_skyrim(817, 32, 38, 214, 140, 32, 38, 214, 140, 320, 210, fov_out.Get(), 268.0F, 200.0F);
    const auto fo4_se_rel = publish_skyrim(818, 289, 38, 214, 140, 289, 38, 214, 140, 320, 210, fov_out.Get(), 268.0F, 200.0F);
    const auto fo4_se_left = xrfg::resolve_dlss_motion_vectors(skyrim_eye_xr.Get(), fixture.queue(), 0, fo4_se_rel, fo4_se_rel);
    const auto fo4_se_right = xrfg::resolve_dlss_motion_vectors(skyrim_eye_xr.Get(), fixture.queue(), 1, fo4_se_rel, fo4_se_rel);
    require(fo4_se_left && fo4_se_right && fo4_se_left->eye_count == 1 && fo4_se_right->eye_count == 1 &&
            fo4_se_left->foveated_packed_match && fo4_se_right->foveated_packed_match &&
            fo4_se_left->eyes[0]->depth_x == 0 && fo4_se_left->eyes[0]->depth_width == 268 &&
            fo4_se_left->eyes[0]->depth_height == 200 &&
            fo4_se_right->eyes[0]->depth_x == 268 && fo4_se_right->eyes[0]->depth_width == 268 &&
            fo4_se_right->eyes[0]->depth_height == 200,
        "single-eye swapchain foveated DRS depth did not expand to full DRS eye rect");
    xrfg::retire_dlss_motion_vector_stream(817);
    xrfg::retire_dlss_motion_vector_stream(818);

    // A CPU publication on another queue is insufficient. Only the actual
    // producer submission attaches the fence to the selected older snapshot.
    ComPtr<ID3D12CommandQueue> consumer;
    D3D12_COMMAND_QUEUE_DESC queue_description{};
    queue_description.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    require_hresult(fixture.device()->CreateCommandQueue(&queue_description, IID_PPV_ARGS(&consumer)),
        "R15 consumer queue");
    left_release = publish(777, color.Get(), false);
    require(!resolve(0, left_release, 0, consumer.Get()),
        "R15 cross-queue CPU publication bypassed submission ownership");
    ID3D12CommandList* lists[] = {recorded.Get()};
    xrfg::report_dlss_motion_vector_submission(fixture.queue(), 1, lists);
    right_release = publish(777, color.Get());
    const auto crossqueue = resolve(0, left_release, right_release, consumer.Get());
    require(crossqueue && crossqueue->eyes[0]->publication == left_release &&
            crossqueue->eyes[0]->producer_fence && crossqueue->eyes[0]->producer_fence_value,
        "R15 older released-eye guide lost its exact producer fence");
    const auto watermark = xrfg::dlss_motion_vector_publications();
    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::retire_disabled_dlss_motion_vector_resources();
    xrfg::configure_dlss_motion_vector_tracking(true);
    require(publish(788, color.Get()) > watermark, "R15 watermark reused an old publication after toggle");
    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::retire_disabled_dlss_motion_vector_resources();
    std::cout << "R15 release-bound guides: right-first shared/separate, stale/spectator, resets, ambiguity, both-eyes evaluations, cross-queue receipts; FSR/OFA/AFW legacy preserved PASS\n";
}

// A game that renders both eyes through one view (UEVR's Synchronized
// Sequential without its ghosting fix) writes each eye's vectors into the
// other eye's image: the shift of a distant point between the eyes'
// projections plus half the motion. Followed through the other eye's vectors
// they reach the eye's own previous image; vectors that already do are copied.
void test_guide_composer(D3D12WarpFixture& fixture) {
    constexpr UINT width = 256;
    constexpr UINT height = 32;
    xrfg::D3D12GuideComposer composer;
    require_hresult(composer.initialize(fixture.device()), "guide composer initialization");
    xrfg::D3D12ReprojectionView view{};
    view.fov = {-0.942477822F, 0.698131740F, 0.872664630F, -0.855211377F};
    const float left = std::tan(view.fov.angle_left);
    const float right = std::tan(view.fov.angle_right);
    // Where a distant point of this (left) eye's image is in the other's, less
    // where it is in this one: the other eye's field of view is the mirror.
    const float shift = (left + right) / (right - left) * float(width);
    const auto run = [&](float b_motion, float r_motion, bool bridged,bool force=false) {
        auto motion = create_and_upload_game_motion(fixture, width, height, {b_motion, r_motion});
        auto r = std::make_shared<xrfg::DlssMotionVectorFrame>();
        r->stream = 1;
        r->epoch = 1;
        r->serial = 1;
        r->motion_vectors = motion;
        r->output_width = r->motion_width = width;
        r->output_height = r->motion_height = height;
        r->motion_slice = 1;
        r->resource_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        auto b = std::make_shared<xrfg::DlssMotionVectorFrame>(*r);
        b->serial = 2;
        b->raw_motion_native_span=1;b->raw_motion_native_span_confirmed=force;
        b->motion_slice = 0;
        if (bridged) b->bridge = r;
        auto set = std::make_shared<xrfg::DlssMotionVectorSet>();
        set->eye_count = 1;
        set->eyes[0] = b;
        std::shared_ptr<const xrfg::DlssMotionVectorSet> composed;
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
            composed = composer.compose(list, 0, set, std::span(&view, 1));
        });
        return std::pair<std::shared_ptr<const xrfg::DlssMotionVectorSet>,
                         std::shared_ptr<const xrfg::DlssMotionVectorSet>>{set, composed};
    };
    // The x of the composed texels in the central half of the middle row.
    const auto read = [&](const xrfg::DlssMotionVectorFrame& frame) {
        const D3D12_RESOURCE_DESC description = frame.motion_vectors->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
        UINT rows = 0;
        UINT64 row_size = 0;
        UINT64 total = 0;
        fixture.device()->GetCopyableFootprints(&description, 0, 1, 0, &layout, &rows, &row_size, &total);
        ComPtr<ID3D12Resource> readback = create_buffer(fixture, D3D12_HEAP_TYPE_READBACK, total,
                                                        D3D12_RESOURCE_STATE_COPY_DEST);
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
            const auto to_copy = transition_barrier(frame.motion_vectors.Get(), frame.resource_state,
                                                    D3D12_RESOURCE_STATE_COPY_SOURCE);
            list->ResourceBarrier(1, &to_copy);
            D3D12_TEXTURE_COPY_LOCATION source{};
            source.pResource = frame.motion_vectors.Get();
            source.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_TEXTURE_COPY_LOCATION destination{};
            destination.pResource = readback.Get();
            destination.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            destination.PlacedFootprint = layout;
            list->CopyTextureRegion(&destination, 0, 0, 0, &source, nullptr);
            const auto back = transition_barrier(frame.motion_vectors.Get(),
                                                 D3D12_RESOURCE_STATE_COPY_SOURCE, frame.resource_state);
            list->ResourceBarrier(1, &back);
        });
        void* mapped = nullptr;
        require_hresult(readback->Map(0, nullptr, &mapped), "map composed vectors");
        const auto half_to_float = [](std::uint16_t h) {
            const std::uint32_t sign = (std::uint32_t(h) & 0x8000U) << 16;
            const std::uint32_t exponent = (h >> 10) & 0x1FU;
            const std::uint32_t mantissa = h & 0x3FFU;
            const std::uint32_t bits =
                exponent == 0 ? sign : sign | ((exponent + 112U) << 23) | (mantissa << 13);
            float value{};
            std::memcpy(&value, &bits, sizeof(value));
            return value;
        };
        std::vector<float> xs;
        const auto* row = static_cast<const std::byte*>(mapped) + layout.Offset +
                          std::size_t(height / 2) * layout.Footprint.RowPitch;
        for (UINT x = width / 4; x < 3 * width / 4; ++x) {
            std::uint16_t h{};
            std::memcpy(&h, row + std::size_t(x) * 4, sizeof(h));
            xs.push_back(half_to_float(h));
        }
        readback->Unmap(0, nullptr);
        return xs;
    };
    constexpr float motion = -10.0F;
    // Into the other eye: followed on to this eye's previous image.
    const auto [cross_set, cross] = run(shift + motion / 2, -shift + motion / 2, true);
    require(cross && cross != cross_set && cross->eyes[0] && !cross->eyes[0]->bridge &&
                cross->eyes[0]->motion_vectors.Get() != cross_set->eyes[0]->motion_vectors.Get(),
        "a bridged eye's vectors were not given a texture of their own");
    require(cross->eyes[0]->motion_snapshot_device.Get()==fixture.device(),
        "composed texture retained its input allocation receipt");
    require(cross->eyes[0]->motion_allocation &&
        cross->eyes[0]->motion_allocation->resource.Get()==cross->eyes[0]->motion_vectors.Get() &&
        cross->eyes[0]->motion_allocation->device.Get()==fixture.device(),
        "composed motion retained the raw input resource binding");
    for (const float x : read(*cross->eyes[0])) {
        require(std::abs(x - motion) < 0.5F,
                "vectors into the other eye did not reach this eye's previous image");
    }
    // Into its own previous image already: copied unchanged.
    const auto [own_set, own] = run(motion, motion, true);
    for (const float x : read(*own->eyes[0])) {
        require(std::abs(x - motion) < 0.5F, "vectors into this eye's own previous image were changed");
    }
    // Without a bridge nothing is recorded.
    const auto [plain_set, plain] = run(motion, motion, false);
    require(plain == plain_set, "an eye without a bridge was composed");
    // Confirmed native N1 can contain only object motion and no projection
    // shift. Chronology still requires B->R->A; the stereo heuristic must not
    // copy it just because the eye projections no longer appear in the field.
    const auto [native_set,native] = run(3.F,5.F,true,true);
    require(native->eyes[0]->raw_motion_native_span==2 && native->eyes[0]->raw_motion_native_span_confirmed,
        "composed native N1 did not advertise its actual same-eye span");
    for(const float x:read(*native->eyes[0]))require(std::abs(x-8.F)<.1F,
        "confirmed N1 was copied instead of following the exact intermediate motion field");
    require(composer.composed() == 3, "the composer's count did not follow the bridged eyes");
}

#include "guide_composer_occlusion.inc"

void test_array_stereo_guide_pairing(D3D12WarpFixture& fixture) {
    const auto texture = [&](UINT width, UINT height, UINT16 slices) {
        auto desc = stereo_texture_description(width, height);
        desc.DepthOrArraySize = slices;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        const auto heap = heap_properties(D3D12_HEAP_TYPE_DEFAULT);
        ComPtr<ID3D12Resource> result;
        require_hresult(fixture.device()->CreateCommittedResource(
            &heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
            nullptr, IID_PPV_ARGS(result.GetAddressOf())), "create array guide test texture");
        return result;
    };
    const auto left_color = texture(64, 32, 1);
    const auto right_color = texture(64, 32, 1);
    const auto motion = texture(32, 16, 1);
    const auto xr_color = texture(68, 40, 2);
    constexpr std::uint64_t left = 101;
    constexpr std::uint64_t right = 202;
    constexpr std::array<float, 3> left_position{10.0F, 20.0F, 30.0F};
    constexpr std::array<float, 3> right_position{10.0F, 20.063F, 30.0F};
    const auto publish = [&](std::uint64_t stream, std::array<float, 3> position, bool camera_valid = true) {
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
            xrfg::DlssMotionVectorPublication publication{
                stream, stream == left ? left_color.Get() : right_color.Get(), motion.Get(), fixture.queue(),
                0, 0, 64, 32, 0, 0, 32, 16, 1.0F, 1.0F, 0.0F, 0.0F,
                D3D12_RESOURCE_STATE_COMMON, false, false, list};
            publication.camera_data_valid = camera_valid;
            publication.camera_position = position;
            publication.camera_right = {0.0F, 1.0F, 0.0F};
            publication.camera_up = {0.0F, 0.0F, 1.0F};
            publication.camera_forward = {-1.0F, 0.0F, 0.0F};
            require(xrfg::publish_dlss_motion_vectors(publication) != nullptr, "publish array guide");
        });
    };
    const auto resolve = [&](std::uint64_t release = 0) {
        return xrfg::resolve_dlss_motion_vectors(xr_color.Get(), fixture.queue(), -1, release);
    };
    const auto check_pair = [&](std::uint64_t serial, std::uint64_t release = 0) {
        const auto pair = resolve(release);
        require(pair && pair->eye_count == 2 && pair->array_guides_in_eye_order &&
            pair->eyes[0] && pair->eyes[0]->stream == left && pair->eyes[0]->serial == serial &&
            pair->eyes[1] && pair->eyes[1]->stream == right && pair->eyes[1]->serial == serial,
            "two-slice DLSS guides did not follow their cameras and XR release");
    };

    xrfg::configure_dlss_motion_vector_tracking(true);
    publish(right, right_position);
    require(!resolve(), "single eye supplied a stereo guide pair");
    publish(left, left_position);
    check_pair(1);
    publish(left, left_position);
    publish(right, right_position);
    check_pair(2);
    const auto release = xrfg::dlss_motion_vector_publications();
    publish(right, right_position);
    publish(right, right_position);
    check_pair(2, release);

    publish(left, left_position, false);
    require(!resolve(), "guide without camera identity defeated the optical-flow fallback");
    publish(left, right_position);
    require(!resolve(), "coincident cameras were treated as a stereo pair");
    publish(left, {10.0F, 20.0F, 31.0F});
    require(!resolve(), "primarily vertical camera separation was treated as stereo");
    publish(left, {10.0F, std::numeric_limits<float>::infinity(), 30.0F});
    require(!resolve(), "non-finite camera metadata was treated as stereo");

    publish(left, left_position);
    publish(right, right_position);
    publish(303, right_position);
    require(!resolve(), "three live streams were guessed into a stereo pair");
    xrfg::retire_dlss_motion_vector_stream(303);
    for (int i = 0; i < 5; ++i) publish(right, right_position);
    require(!resolve(), "stale left eye was accepted or replaced by a second right-eye evaluation");
    xrfg::configure_dlss_motion_vector_tracking(false);
}

void test_dlss_motion_vector_stereo_stream_pairing(D3D12WarpFixture& fixture) {
    xrfg::configure_dlss_motion_vector_tracking(true);
    constexpr UINT width = 64;
    constexpr UINT height = 32;
    const auto create_texture = [&](UINT texture_width, UINT texture_height, UINT16 slices) {
        D3D12_RESOURCE_DESC description =
            stereo_texture_description(texture_width, texture_height);
        description.DepthOrArraySize = slices;
        description.Flags = D3D12_RESOURCE_FLAG_NONE;
        const D3D12_HEAP_PROPERTIES properties = heap_properties(D3D12_HEAP_TYPE_DEFAULT);
        ComPtr<ID3D12Resource> texture;
        require_hresult(fixture.device()->CreateCommittedResource(
            &properties, D3D12_HEAP_FLAG_NONE, &description,
            D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(texture.GetAddressOf())),
            "create DLSS provenance texture");
        return texture;
    };
    const auto shared_output = create_texture(width, height, 1);
    const auto left_output = create_texture(width, height, 1);
    const auto right_output = create_texture(width, height, 1);
    const auto motion = create_texture(width / 2, height / 2, 1);
    const auto xr_output = create_texture(width, height, 2);
    const auto xr_double_wide = create_texture(width * 2, height, 1);

    fixture.execute_and_wait([&](ID3D12GraphicsCommandList* command_list) {
        xrfg::DlssMotionVectorPublication verified_publication{
            101, shared_output.Get(), motion.Get(), fixture.queue(), 0, 0, width, height,
            0, 0, width / 2, height / 2, 1.0F, 1.0F, 0.0F, 0.0F,
            D3D12_RESOURCE_STATE_COMMON, false, false, command_list};
        verified_publication.verified_producer_device = fixture.device();
        verified_publication.camera_position = {1.0F, 2.0F, 3.0F};
        verified_publication.camera_up = {0.0F, 1.0F, 0.0F};
        verified_publication.camera_right = {1.0F, 0.0F, 0.0F};
        verified_publication.camera_forward = {0.0F, 0.0F, -1.0F};
        verified_publication.camera_fov_vertical = 1.25F;
        verified_publication.camera_data_valid = true;
        verified_publication.output_resource_state =
            D3D12_RESOURCE_STATE_COMMON;
        verified_publication.snapshot_output = true;
        xrfg::publish_dlss_motion_vectors(verified_publication);
        verified_publication.stream = 202;
        verified_publication.camera_position[0] = 1.063F;
        verified_publication.snapshot_output = false;
        xrfg::publish_dlss_motion_vectors(verified_publication);
    });

    const auto resolved = xrfg::resolve_dlss_motion_vectors(
        xr_output.Get(), fixture.queue());
    require(resolved && resolved->eye_count == 2 && resolved->eyes[0] &&
            resolved->eyes[1] && resolved->eyes[0]->stream == 101 &&
            resolved->eyes[1]->stream == 202 &&
            resolved->eyes[0]->motion_vectors.Get() != motion.Get() &&
            resolved->eyes[1]->motion_vectors.Get() != motion.Get() &&
            resolved->eyes[0]->motion_vectors.Get() !=
                resolved->eyes[1]->motion_vectors.Get() &&
            resolved->eyes[0]->output.Get() != shared_output.Get() &&
            resolved->eyes[1]->output.Get() == shared_output.Get() &&
            resolved->eyes[0]->output_slice == 0 &&
            resolved->eyes[1]->output_slice == 0 &&
            resolved->eyes[0]->camera_data_valid &&
            resolved->eyes[0]->camera_position[0] == 1.0F &&
            resolved->eyes[0]->camera_position[1] == 2.0F &&
            resolved->eyes[0]->camera_position[2] == 3.0F &&
            resolved->eyes[0]->camera_forward[2] == -1.0F &&
            resolved->eyes[0]->camera_fov_vertical == 1.25F,
        "two DLSS streams were not associated with the XR stereo image");
    const auto double_wide = xrfg::resolve_dlss_motion_vectors(
        xr_double_wide.Get(), fixture.queue());
    require(double_wide && double_wide->eye_count == 2 &&
            double_wide->eyes[0] && double_wide->eyes[1] &&
            double_wide->eyes[0]->stream == 101 &&
            double_wide->eyes[1]->stream == 202 &&
            double_wide->eyes[0]->output_x == 0 && double_wide->eyes[1]->output_x == width &&
            double_wide->eyes[0]->motion_x == 0 && double_wide->eyes[1]->motion_x == 0,
        "two eye-sized DLSS streams were not associated with double-wide XR");
    const auto mono = xrfg::resolve_dlss_motion_vectors(
        left_output.Get(), fixture.queue());
    require(mono && mono->eye_count == 1 && mono->eyes[0],
        "ordinary mono output was changed by double-wide stream detection");
    require(resolved->eyes[0]->output.Get() != left_output.Get(),
        "diagnostic DLSS output was retained by alias instead of snapshot");

    // Changing the publication order must preserve the camera-based eye match.
    fixture.execute_and_wait([&](ID3D12GraphicsCommandList* command_list) {
        xrfg::DlssMotionVectorPublication publication{
            202, shared_output.Get(), motion.Get(), fixture.queue(), 0, 0, width, height,
            0, 0, width / 2, height / 2, 1.0F, 1.0F, 0.0F, 0.0F,
            D3D12_RESOURCE_STATE_COMMON, false, false, command_list};
        publication.camera_data_valid = true;
        publication.camera_right = {1.0F, 0.0F, 0.0F};
        publication.camera_position = {1.063F, 2.0F, 3.0F};
        xrfg::publish_dlss_motion_vectors(publication);
        publication.stream = 101;
        publication.camera_position[0] = 1.0F;
        xrfg::publish_dlss_motion_vectors(publication);
    });
    const auto reordered = xrfg::resolve_dlss_motion_vectors(
        xr_output.Get(), fixture.queue());
    require(reordered && reordered->eyes[0]->stream == 101 &&
            reordered->eyes[1]->stream == 202 &&
            reordered->eyes[0]->serial == 2 &&
            reordered->eyes[1]->serial == 2 &&
            reordered->eyes[0]->output.Get() == shared_output.Get() &&
            reordered->eyes[1]->output.Get() == resolved->eyes[1]->output.Get() &&
            reordered->eyes[0]->output.Get() == reordered->eyes[1]->output.Get(),
        "DLSS stream pairing changed eye assignment with evaluation order");

    const auto tracked = xrfg::dlss_motion_vector_statistics();
    require(tracked.published == 4 && tracked.snapshot_copies == 5 &&
            tracked.snapshot_failures == 0 && tracked.matched == 4 &&
            tracked.resolve_missing_streams == 0 &&
            tracked.resolve_stale_pairs == 0,
        "DLSS stream diagnostics did not account for the stereo pair");
    xrfg::report_dlss_motion_vector_use();
    const auto used = xrfg::dlss_motion_vector_statistics();
    require(used.status == xrfg::DlssMotionVectorStatus::used && used.used == 1 &&
            used.last_used_publication == std::max(
                reordered->eyes[0]->publication, reordered->eyes[1]->publication),
        "DLSS stream diagnostics did not retain the last successful use");
    fixture.execute_and_wait([&](ID3D12GraphicsCommandList* command_list) {
        xrfg::publish_dlss_motion_vectors({
            101, shared_output.Get(), motion.Get(), fixture.queue(), 0, 0, width, height,
            0, 0, width / 2, height / 2, 1.0F, 1.0F, 0.0F, 0.0F,
            D3D12_RESOURCE_STATE_COMMON, false, false, command_list});
    });
    require(xrfg::dlss_motion_vector_statistics().status ==
                xrfg::DlssMotionVectorStatus::used,
        "a new DLSS publication falsely demoted a recently used vector route");

    // UEVR Native Stereo publishes one eye-sized DLSS output per stream for
    // a single double-wide XR resource. The Witcher array-stereo assertions
    // above still cover the shared-output topology.
    const auto native_left = create_texture(width, height, 1);
    const auto native_right = create_texture(width, height, 1);
    const auto native_xr = create_texture(width * 2, height, 1);
    fixture.execute_and_wait([&](ID3D12GraphicsCommandList* command_list) {
        xrfg::publish_dlss_motion_vectors({
            303, native_left.Get(), motion.Get(), fixture.queue(),
            0, 0, width, height, 0, 0, width / 2, height / 2,
            1.0F, 1.0F, 0.0F, 0.0F,
            D3D12_RESOURCE_STATE_COMMON, false, false, command_list});
        xrfg::publish_dlss_motion_vectors({
            404, native_right.Get(), motion.Get(), fixture.queue(),
            0, 0, width, height, 0, 0, width / 2, height / 2,
            1.0F, 1.0F, 0.0F, 0.0F,
            D3D12_RESOURCE_STATE_COMMON, false, false, command_list});
    });
    const auto native_guides = xrfg::resolve_dlss_motion_vectors(
        native_xr.Get(), fixture.queue());
    require(native_guides && native_guides->eye_count == 2 &&
            native_guides->eyes[0] && native_guides->eyes[1] &&
            native_guides->eyes[0]->stream == 303 &&
            native_guides->eyes[1]->stream == 404,
        "Native Stereo did not select its two eye-sized DLSS streams");
    const auto native_mono = xrfg::resolve_dlss_motion_vectors(
        native_left.Get(), fixture.queue());
    require(native_mono && native_mono->eye_count == 1,
        "ordinary mono resolution changed with Native Stereo guides");
    // The pair must be recent: a stream the game stopped evaluating keeps its
    // last frame, and nine publications of another stream later the eye-sized
    // pair is stale (Cheeky Foveated DLSS toggling foveation off and on).
    const auto unrelated_output = create_texture(24, 24, 1);
    for (int n = 0; n < 9; ++n)
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* command_list) {
            xrfg::publish_dlss_motion_vectors({
                505, unrelated_output.Get(), motion.Get(), fixture.queue(), 0, 0, 24, 24,
                0, 0, width / 2, height / 2, 1.0F, 1.0F, 0.0F, 0.0F,
                D3D12_RESOURCE_STATE_COMMON, false, false, command_list});
        });
    const auto stale_native = xrfg::resolve_dlss_motion_vectors(
        native_xr.Get(), fixture.queue());
    require(!stale_native || stale_native->eye_count != 2,
        "a stale eye-sized pair was still matched to the double-wide image");
    xrfg::retire_dlss_motion_vector_stream(505);

    xrfg::configure_dlss_motion_vector_tracking(false);
    require(!xrfg::resolve_dlss_motion_vectors(xr_output.Get(), fixture.queue()),
        "disabled DLSS vector tracking still resolved a pair");
    xrfg::configure_dlss_motion_vector_tracking(true);
    require(!xrfg::resolve_dlss_motion_vectors(xr_output.Get(), fixture.queue()),
        "re-enabled DLSS vector tracking exposed a stale pair");

    const auto publish_alternating_eye = [&](ID3D12Resource* eye_output) {
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* command_list) {
            xrfg::publish_dlss_motion_vectors({
                303, eye_output, motion.Get(), fixture.queue(), 0, 0, width, height,
                0, 0, width / 2, height / 2, 1.0F, 1.0F, 0.0F, 0.0F,
                D3D12_RESOURCE_STATE_COMMON, false, false, command_list});
        });
    };
    publish_alternating_eye(left_output.Get());
    require(!xrfg::resolve_dlss_motion_vectors(
                std::uint32_t{2}, fixture.queue()),
        "single DLSS stream resolved before the second eye arrived");
    publish_alternating_eye(right_output.Get());
    const auto alternating_ab = xrfg::resolve_dlss_motion_vectors(
        std::uint32_t{2}, fixture.queue());
    require(alternating_ab && alternating_ab->eyes[0] && alternating_ab->eyes[1] &&
            alternating_ab->eyes[0]->stream == 303 &&
            alternating_ab->eyes[1]->stream == 303 &&
            alternating_ab->eyes[0]->serial == 1 &&
            alternating_ab->eyes[1]->serial == 2 &&
            alternating_ab->eyes[0]->previous_serial == 0 &&
            alternating_ab->eyes[1]->previous_serial == 0,
        "single alternating DLSS stream did not form its first stereo pair");
    publish_alternating_eye(left_output.Get());
    require(!xrfg::resolve_dlss_motion_vectors(
                std::uint32_t{2}, fixture.queue()),
        "single alternating DLSS stream exposed a half-updated stereo pair");
    publish_alternating_eye(right_output.Get());
    const auto alternating_cd = xrfg::resolve_dlss_motion_vectors(
        std::uint32_t{2}, fixture.queue());
    require(alternating_cd && alternating_cd->eyes[0] && alternating_cd->eyes[1] &&
            alternating_cd->eyes[0]->serial == 3 &&
            alternating_cd->eyes[1]->serial == 4 &&
            alternating_cd->eyes[0]->previous_serial == 1 &&
            alternating_cd->eyes[1]->previous_serial == 2,
        "single alternating DLSS stream lost per-eye temporal continuity");

    // Snapshot allocation must sanitize source-specific flags, layout, and
    // alignment (e.g. RE Engine tight alignment / simultaneous access /
    // DENY_SHADER_RESOURCE / cross-adapter row-major) so CreateCommittedResource
    // never fails with E_INVALIDARG (1187 b=5 c=0x80070057).
    {
        const D3D12_HEAP_PROPERTIES default_heap = heap_properties(D3D12_HEAP_TYPE_DEFAULT);
        D3D12_RESOURCE_DESC mv_desc{};
        mv_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        mv_desc.Width = width / 2;
        mv_desc.Height = height / 2;
        mv_desc.DepthOrArraySize = 1;
        mv_desc.MipLevels = 2;
        mv_desc.Format = DXGI_FORMAT_R16G16_FLOAT;
        mv_desc.SampleDesc.Count = 1;
        mv_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        mv_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS |
            D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS;
        ComPtr<ID3D12Resource> special_mv;
        require_hresult(fixture.device()->CreateCommittedResource(
            &default_heap, D3D12_HEAP_FLAG_NONE, &mv_desc,
            D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(special_mv.GetAddressOf())),
            "failed to create simultaneous-access multi-mip motion texture");

        D3D12_RESOURCE_DESC depth_desc{};
        depth_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        depth_desc.Width = width / 2;
        depth_desc.Height = height / 2;
        depth_desc.DepthOrArraySize = 1;
        depth_desc.MipLevels = 1;
        depth_desc.Format = DXGI_FORMAT_R32_TYPELESS;
        depth_desc.SampleDesc.Count = 1;
        depth_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        depth_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
            D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
        ComPtr<ID3D12Resource> deny_srv_depth;
        require_hresult(fixture.device()->CreateCommittedResource(
            &default_heap, D3D12_HEAP_FLAG_NONE, &depth_desc,
            D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(deny_srv_depth.GetAddressOf())),
            "failed to create DENY_SHADER_RESOURCE depth texture");

        std::shared_ptr<const xrfg::DlssMotionVectorFrame> sanitized_frame;
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* command_list) {
            xrfg::DlssMotionVectorPublication pub{};
            pub.stream = 606;
            pub.output = left_output.Get();
            pub.motion_vectors = special_mv.Get();
            pub.depth = deny_srv_depth.Get();
            pub.producer_queue = fixture.queue();
            pub.producer_command_list = command_list;
            pub.verified_producer_device = fixture.device();
            pub.output_width = width;
            pub.output_height = height;
            pub.motion_width = width / 2;
            pub.motion_height = height / 2;
            pub.depth_width = width / 2;
            pub.depth_height = height / 2;
            pub.scale_x = 1.0F;
            pub.scale_y = 1.0F;
            pub.resource_state = D3D12_RESOURCE_STATE_COMMON;
            pub.depth_resource_state = D3D12_RESOURCE_STATE_COMMON;
            pub.frame_time_delta_ms = 16.6667F;
            pub.camera_near = 0.1F;
            pub.camera_far = 1000.0F;
            sanitized_frame = xrfg::publish_dlss_motion_vectors(pub);
        });
        require(sanitized_frame && sanitized_frame->motion_vectors && sanitized_frame->depth,
            "snapshot sanitization publication failed");
        const auto mv_snap = sanitized_frame->motion_vectors->GetDesc();
        const auto dz_snap = sanitized_frame->depth->GetDesc();
        require(mv_snap.MipLevels == 1 &&
                mv_snap.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN &&
                mv_snap.Flags == D3D12_RESOURCE_FLAG_NONE,
            "motion snapshot did not sanitize mip levels, layout, or flags");
        require(dz_snap.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN &&
                dz_snap.Flags == D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
            "depth snapshot did not preserve ALLOW_DEPTH_STENCIL while stripping DENY_SHADER_RESOURCE");

        D3D12_RESOURCE_DESC cross_desc{};
        cross_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        cross_desc.Width = width / 2;
        cross_desc.Height = height / 2;
        cross_desc.DepthOrArraySize = 1;
        cross_desc.MipLevels = 1;
        cross_desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        cross_desc.SampleDesc.Count = 1;
        cross_desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        cross_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER;
        ComPtr<ID3D12Resource> cross_mv;
        if (SUCCEEDED(fixture.device()->CreateCommittedResource(
                &default_heap,
                D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER,
                &cross_desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                IID_PPV_ARGS(cross_mv.GetAddressOf())))) {
            std::shared_ptr<const xrfg::DlssMotionVectorFrame> cross_frame;
            fixture.execute_and_wait([&](ID3D12GraphicsCommandList* command_list) {
                xrfg::DlssMotionVectorPublication pub{};
                pub.stream = 607;
                pub.output = left_output.Get();
                pub.motion_vectors = cross_mv.Get();
                pub.producer_queue = fixture.queue();
                pub.producer_command_list = command_list;
                pub.verified_producer_device = fixture.device();
                pub.output_width = width;
                pub.output_height = height;
                pub.motion_width = width / 2;
                pub.motion_height = height / 2;
                pub.scale_x = 1.0F;
                pub.scale_y = 1.0F;
                pub.resource_state = D3D12_RESOURCE_STATE_COMMON;
                cross_frame = xrfg::publish_dlss_motion_vectors(pub);
            });
            require(cross_frame && cross_frame->motion_vectors,
                "cross-adapter row-major motion texture failed snapshot allocation");
            const auto snap = cross_frame->motion_vectors->GetDesc();
            require(snap.Layout == D3D12_TEXTURE_LAYOUT_UNKNOWN &&
                    snap.Flags == D3D12_RESOURCE_FLAG_NONE,
                "cross-adapter row-major motion snapshot retained incompatible layout or flags");
            xrfg::retire_dlss_motion_vector_stream(607);
        }
        xrfg::retire_dlss_motion_vector_stream(606);
    }

    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::retire_disabled_dlss_motion_vector_resources();
    xrfg::retire_dlss_motion_vector_stream(101);
    xrfg::retire_dlss_motion_vector_stream(202);
    xrfg::retire_dlss_motion_vector_stream(303);
    xrfg::retire_dlss_motion_vector_stream(404);
}

void test_dlss_motion_vector_submission_handoff(D3D12WarpFixture& fixture) {
    xrfg::configure_dlss_motion_vector_tracking(true);
    constexpr UINT width = 64;
    constexpr UINT height = 32;
    const auto create_texture = [&](UINT texture_width, UINT texture_height) {
        D3D12_RESOURCE_DESC description =
            stereo_texture_description(texture_width, texture_height);
        description.DepthOrArraySize = 1;
        description.Flags = D3D12_RESOURCE_FLAG_NONE;
        const D3D12_HEAP_PROPERTIES properties =
            heap_properties(D3D12_HEAP_TYPE_DEFAULT);
        ComPtr<ID3D12Resource> texture;
        require_hresult(fixture.device()->CreateCommittedResource(
            &properties, D3D12_HEAP_FLAG_NONE, &description,
            D3D12_RESOURCE_STATE_COMMON, nullptr,
            IID_PPV_ARGS(texture.GetAddressOf())),
            "create DLSS submission-handoff texture");
        return texture;
    };

    D3D12_COMMAND_QUEUE_DESC queue_description{};
    queue_description.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> producer_queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> command_list;
    require_hresult(fixture.device()->CreateCommandQueue(
        &queue_description, IID_PPV_ARGS(producer_queue.GetAddressOf())),
        "create distinct DLSS producer queue");
    require_hresult(fixture.device()->CreateCommandAllocator(
        D3D12_COMMAND_LIST_TYPE_DIRECT,
        IID_PPV_ARGS(allocator.GetAddressOf())),
        "create DLSS producer allocator");
    require_hresult(fixture.device()->CreateCommandList(
        0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr,
        IID_PPV_ARGS(command_list.GetAddressOf())),
        "create DLSS producer command list");

    const auto output = create_texture(width, height);
    const auto motion = create_texture(width / 2, height / 2);
    const auto xr_output = create_texture(width, height);
    ComPtr<ReportedDeviceAlias> binding_device;
    binding_device.Attach(new ReportedDeviceAlias(fixture.device(), true));
    ComPtr<QueueWithReportedDeviceAlias> binding_queue;
    binding_queue.Attach(new QueueWithReportedDeviceAlias(
        fixture.queue(), binding_device.Get(), true));
    ComPtr<ID3D12Device> canonical_device;
    ComPtr<ID3D12CommandQueue> canonical_queue;
    require_hresult(xrfg::d3d_native::canonical_binding(
        binding_device.Get(), binding_queue.Get(), canonical_device, canonical_queue),
        "canonicalize Streamline D3D12 XR binding");
    require(canonical_device.Get() == fixture.device() &&
        canonical_queue.Get() == fixture.queue(), "XR binding retained wrapper identities");
    xrfg::DlssMotionVectorPublication publication{
        404, output.Get(), motion.Get(), producer_queue.Get(), 0, 0,
        width, height, 0, 0, width / 2, height / 2,
        1.0F, 1.0F, 0.0F, 0.0F, D3D12_RESOURCE_STATE_COMMON,
        false, false, command_list.Get()};
    publication.verified_producer_device = fixture.device();
    xrfg::publish_dlss_motion_vectors(publication);
    require(!xrfg::resolve_dlss_motion_vectors(
                xr_output.Get(), fixture.queue()),
        "unsubmitted DLSS snapshots crossed queues without synchronization");
    require(!xrfg::resolve_dlss_motion_vectors(xr_output.Get(), canonical_queue.Get()),
        "canonical binding bypassed the producer submission fence");

    require_hresult(command_list->Close(), "close DLSS producer command list");
    ID3D12CommandList* submitted[] = {command_list.Get()};
    producer_queue->ExecuteCommandLists(1, submitted);
    xrfg::report_dlss_motion_vector_submission(
        producer_queue.Get(), 1, submitted);

    require(!xrfg::resolve_dlss_motion_vectors(xr_output.Get(), binding_queue.Get()),
        "wrapper mismatch counterexample no longer exercises the MSFS rejection");

    const auto resolved = xrfg::resolve_dlss_motion_vectors(
        xr_output.Get(), canonical_queue.Get());
    require(resolved && resolved->eye_count == 1 && resolved->eyes[0] &&
            resolved->eyes[0]->stream == 404 &&
            resolved->eyes[0]->producer_fence &&
            resolved->eyes[0]->producer_fence_value != 0,
        "submitted DLSS snapshots did not cross queues through the fence handoff");
    const auto known_left = xrfg::resolve_dlss_motion_vectors(
        xr_output.Get(), canonical_queue.Get(), 0);
    require(known_left && known_left->eyes[0]->producer_fence_value != 0 &&
            !xrfg::resolve_dlss_motion_vectors(xr_output.Get(), canonical_queue.Get(), 1),
        "known-eye resolution lost its producer fence or borrowed a missing opposite eye");
    ComPtr<ReportedDeviceAlias> unknown_device;
    unknown_device.Attach(new ReportedDeviceAlias(fixture.device()));
    require(FAILED(xrfg::d3d_native::canonical_binding(
        unknown_device.Get(), binding_queue.Get(), canonical_device, canonical_queue)) &&
        !canonical_device && !canonical_queue,
        "same adapter admitted an unproven binding device identity");
    fixture.execute_and_wait([](ID3D12GraphicsCommandList*) {});

    xrfg::configure_dlss_motion_vector_tracking(false);
    xrfg::retire_disabled_dlss_motion_vector_resources();
    xrfg::retire_dlss_motion_vector_stream(404);
}

void test_dlss_motion_vector_gpu_ingress(
    D3D12WarpFixture& fixture,
    xrfg::D3D12OpticalFlowBackend backend =
        xrfg::D3D12OpticalFlowBackend::fidelity_fx, bool packed = false) {
    constexpr UINT width = 256;
    constexpr UINT height = 128;
    constexpr UINT motion_width = width / 2;
    constexpr UINT motion_height = height / 2;
    constexpr UINT margin = 16;
    const std::array<int, kEyeCount> translation{8, -8};

    std::array<ComPtr<ID3D12Resource>, 2> sources{
        create_source_texture(fixture, width, height),
        create_source_texture(fixture, width, height),
    };
    std::array<ComPtr<ID3D12Resource>, 2> current_destinations{
        create_source_texture(fixture, width, height),
        create_source_texture(fixture, width, height),
    };
    std::array<ComPtr<ID3D12Resource>, 1> synthetic_destinations{
        create_source_texture(fixture, width, height),
    };
    std::array<ID3D12Resource*, 2> source_pointers{
        sources[0].Get(), sources[1].Get()};
    std::array<ID3D12Resource*, 2> current_destination_pointers{
        current_destinations[0].Get(), current_destinations[1].Get()};
    std::array<ID3D12Resource*, 1> synthetic_destination_pointers{
        synthetic_destinations[0].Get()};

    const StereoPattern previous = translated_motion_pattern(width, height, {0, 0});
    const StereoPattern current = translated_motion_pattern(width, height, translation);
    const StereoPattern expected = translated_motion_pattern(width, height, {4, -4});
    const StereoPattern unscaled_expected = translated_motion_pattern(width, height, {2, -2});
    const StereoPattern same_pixel_blend = midpoint_pattern(previous, current);
    upload_pattern(fixture, sources[0].Get(), previous);
    upload_pattern(fixture, sources[1].Get(), current);
    const auto pack = [&](ID3D12Resource* input) {
        auto result = create_single_slice_texture(fixture, width * 2, height);
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list) {
            std::array barriers{transition_barrier(input, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE),
                transition_barrier(result.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_DEST)};
            list->ResourceBarrier(UINT(barriers.size()), barriers.data());
            for (UINT eye=0;eye<2;++eye) {
                D3D12_TEXTURE_COPY_LOCATION src{},dst{};src.pResource=input;
                src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;src.SubresourceIndex=eye;
                dst.pResource=result.Get();dst.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                list->CopyTextureRegion(&dst,eye*width,0,0,&src,nullptr);
            }
            for(auto& barrier:barriers)std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);
            list->ResourceBarrier(UINT(barriers.size()),barriers.data());
        });
        return result;
    };
    if (packed) {
        for(auto& source:sources)source=pack(source.Get());
        for(auto& image:current_destinations)image=create_single_slice_texture(fixture,width*2,height);
        for(auto& image:synthetic_destinations)image=create_single_slice_texture(fixture,width*2,height);
        for(UINT i=0;i<2;++i){source_pointers[i]=sources[i].Get();current_destination_pointers[i]=current_destinations[i].Get();}
        synthetic_destination_pointers[0]=synthetic_destinations[0].Get();
    }
    ComPtr<ID3D12Resource> game_motion = create_and_upload_game_motion(
        fixture,
        motion_width,
        motion_height,
        {static_cast<float>(translation[0]) * motion_width / width,
         static_cast<float>(translation[1]) * motion_width / width});

    auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
    require(
        operation_succeeded(history->initialize(
            fixture.device(), fixture.queue(), source_pointers,
            D3D12_RESOURCE_STATE_RENDER_TARGET)),
        "DLSS-motion history initialization failed");
    xrfg::D3D12FrameSynthesizer synthesizer;
    require(
        operation_succeeded(synthesizer.initialize(
            fixture.device(), fixture.queue(), history,
            current_destination_pointers, synthetic_destination_pointers,
            kFormat, D3D12_RESOURCE_STATE_RENDER_TARGET, backend)),
        "DLSS-motion synthesizer initialization failed");

    auto frame_a = std::make_shared<xrfg::DlssMotionVectorFrame>();
    frame_a->stream = 17;
    frame_a->epoch = 3;
    frame_a->serial = 1;
    frame_a->motion_vectors = game_motion;
    frame_a->producer_queue = fixture.queue();
    frame_a->output_width = width;
    frame_a->output_height = height;
    frame_a->motion_width = motion_width;
    frame_a->motion_height = motion_height;
    frame_a->resource_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    auto frame_b = std::make_shared<xrfg::DlssMotionVectorFrame>(*frame_a);
    frame_b->previous_serial = 1;
    frame_b->serial = 2;
    auto frame_a_right = std::make_shared<xrfg::DlssMotionVectorFrame>(*frame_a);
    frame_a_right->motion_slice = 1;
    auto frame_b_right = std::make_shared<xrfg::DlssMotionVectorFrame>(*frame_b);
    frame_b_right->motion_slice = 1;
    if(packed)frame_a_right->output_x=frame_b_right->output_x=width;
    auto set_a = std::make_shared<xrfg::DlssMotionVectorSet>();
    set_a->eye_count = kEyeCount;
    set_a->eyes = {frame_a, frame_a_right};
    auto set_b = std::make_shared<xrfg::DlssMotionVectorSet>();
    set_b->eye_count = kEyeCount;
    set_b->eyes = {frame_b, frame_b_right};

    ReprojectionViews views = make_reprojection_views();
    if(packed)for(UINT eye=0;eye<2;++eye){views[eye].array_slice=0;views[eye].image_rect={eye*width,0,width,height};}
    xrfg::D3D12HistoryCaptureTicket capture_a{};
    require(
        operation_succeeded(history->capture(0, &capture_a)) &&
            operation_succeeded(history->commit(capture_a)),
        "DLSS-motion capture A failed");
    xrfg::D3D12FrameSynthesisTicket prime{};
    require(
        operation_succeeded(synthesizer.submit_prime(
            capture_a, views, 0, &prime, set_a)),
        "DLSS-motion prime failed");
    require_frame_start_gate(synthesizer, "embedded test frame-start gate");

    xrfg::D3D12HistoryCaptureTicket capture_b{};
    require(
        operation_succeeded(history->capture(1, &capture_b)) &&
            operation_succeeded(history->commit(capture_b)),
        "DLSS-motion capture B failed");
    const auto statistics_before = xrfg::dlss_motion_vector_statistics();
    xrfg::D3D12FrameSynthesisTicket pair{};
    require(
        operation_succeeded(synthesizer.submit_pair(
            capture_b, views, views, 0, 1, &pair, std::nullopt, set_b)),
        "DLSS-motion pair failed");
    fixture.execute_and_wait([](ID3D12GraphicsCommandList*) {});
    const auto statistics_after = xrfg::dlss_motion_vector_statistics();
    require(
        statistics_after.used == statistics_before.used + 1 &&
            statistics_after.status == xrfg::DlssMotionVectorStatus::used,
        "DLSS-motion path was not selected by the GPU synthesizer");

    auto read_image = synthetic_destinations[0];
    if(packed) {
        read_image=create_source_texture(fixture,width,height);
        fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list){
            std::array barriers{transition_barrier(synthetic_destinations[0].Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COPY_SOURCE),
                transition_barrier(read_image.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COPY_DEST)};
            list->ResourceBarrier(UINT(barriers.size()),barriers.data());
            for(UINT eye=0;eye<2;++eye){
                D3D12_TEXTURE_COPY_LOCATION src{},dst{};src.pResource=synthetic_destinations[0].Get();
                src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;dst.pResource=read_image.Get();
                dst.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;dst.SubresourceIndex=eye;
                const D3D12_BOX box{eye*width,0,0,(eye+1)*width,height,1};
                list->CopyTextureRegion(&dst,0,0,0,&src,&box);
            }
            for(auto& barrier:barriers)std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);
            list->ResourceBarrier(UINT(barriers.size()),barriers.data());
        });
    }
    const StereoPattern actual=readback_pattern(fixture,read_image.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET);
    // The normal backend invocation above proves shader sampling. The NVIDIA
    // fixture reuses this case specifically to exercise its extra work-list
    // lifetime while game motion bypasses OFA; rounding can make its confidence
    // result byte-identical to the smooth same-pixel reference.
    if (backend != xrfg::D3D12OpticalFlowBackend::nvidia) {
        require(actual != same_pixel_blend,
            "DLSS-motion texture was not consumed by the synthesis shader");
    }
    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        const double actual_error = mean_absolute_rgb_error(
            actual, expected, width, height, eye, margin);
        const double blend_error = mean_absolute_rgb_error(
            same_pixel_blend, expected, width, height, eye, margin);
        const double unscaled_error = mean_absolute_rgb_error(
            actual, unscaled_expected, width, height, eye, margin);
        const double previous_error = mean_absolute_rgb_error(
            previous, expected, width, height, eye, margin);
        const double current_error = mean_absolute_rgb_error(
            current, expected, width, height, eye, margin);
        std::cout << "DLSS motion eye=" << eye
                  << " synthetic_mae=" << actual_error
                  << " unscaled_mae=" << unscaled_error
                  << " blend_mae=" << blend_error << '\n';
        require(
            actual_error < unscaled_error &&
                actual_error < previous_error && actual_error < current_error,
            "DLSS-motion low-resolution vectors were not converted to output space for eye " +
                std::to_string(eye));
    }

    // Exercise enough advancing pairs to reuse a work slot. NVIDIA owns an
    // additional OFA command list per slot even though this path bypasses OFA.
    std::uint64_t guide_serial = frame_b->serial;
    for (UINT iteration = 0; iteration < 3; ++iteration) {
        const std::uint32_t source_index = iteration % 2U;
        xrfg::D3D12HistoryCaptureTicket capture{};
        require(
            operation_succeeded(history->capture(source_index, &capture)) &&
                operation_succeeded(history->commit(capture)),
            "DLSS-motion slot-reuse capture failed");
        auto guide_left = std::make_shared<xrfg::DlssMotionVectorFrame>(*frame_b);
        guide_left->previous_serial = guide_serial;
        guide_left->serial = ++guide_serial;
        auto guide_right = std::make_shared<xrfg::DlssMotionVectorFrame>(*guide_left);
        guide_right->motion_slice = 1;
        if(packed)guide_right->output_x=width;
        auto guide = std::make_shared<xrfg::DlssMotionVectorSet>();
        guide->eye_count = kEyeCount;
        guide->eyes = {guide_left, guide_right};
        xrfg::D3D12FrameSynthesisTicket advancing{};
        require(
            operation_succeeded(synthesizer.submit_pair(
                capture, views, views, 0, source_index, &advancing,
                std::nullopt, guide)),
            "DLSS-motion work-slot reuse failed");
        fixture.execute_and_wait([](ID3D12GraphicsCommandList*) {});
    }
    require(
        operation_succeeded(synthesizer.wait_for_idle()),
        "DLSS-motion final drain failed");
    require(
        operation_succeeded(history->invalidate()),
        "DLSS-motion history invalidate failed");
}

enum class VectorScene { occlusion, overlay, fade };
void test_dlss_motion_vector_occlusion_edges(D3D12WarpFixture& fixture, VectorScene kind) {
    constexpr UINT width = 256, height = 128;
    constexpr int object_left = 72, object_width = 80, object_top = 32, object_bottom = 96;
    constexpr int background_motion = 6;
    const bool overlay = kind == VectorScene::overlay, fade = kind == VectorScene::fade;
    const int object_motion = overlay ? 0 : fade ? background_motion : 20;
    const auto make_scene = [&](int background_shift, int object_shift, float brightness = 1.0F) {
        StereoPattern pattern;
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            auto& bytes = pattern[eye];
            bytes.resize(static_cast<std::size_t>(width) * height * kBytesPerPixel);
            for (UINT y = 0; y < height; ++y) {
                for (UINT x = 0; x < width; ++x) {
                    const int ox = static_cast<int>(x) - object_shift;
                    const bool object = static_cast<int>(y) >= object_top &&
                        static_cast<int>(y) < object_bottom && ox >= object_left &&
                        ox < object_left + object_width;
                    const int bx = static_cast<int>(x) - background_shift + 64;
                    const RgbaBytes color = object
                        ? ((ox / 5) % 2 ? RgbaBytes{240, 210, 40, 255} : RgbaBytes{30, 60, 200, 255})
                        : RgbaBytes{static_cast<std::uint8_t>(40 + (bx * 13 + static_cast<int>(y) * 5) % 160),
                                    static_cast<std::uint8_t>(60 + ((bx / 3) % 7) * 20 + eye * 9),
                                    static_cast<std::uint8_t>(90 + (bx * 7) % 120), 255};
                    const RgbaBytes lit{static_cast<std::uint8_t>(std::lround(color[0] * brightness)),
                                        static_cast<std::uint8_t>(std::lround(color[1] * brightness)),
                                        static_cast<std::uint8_t>(std::lround(color[2] * brightness)), 255};
                    std::copy(lit.begin(), lit.end(), bytes.begin() +
                        (static_cast<std::size_t>(y) * width + x) * kBytesPerPixel);
                }
            }
        }
        return pattern;
    };
    const StereoPattern previous = make_scene(0, 0);
    const StereoPattern current = make_scene(background_motion, object_motion, fade ? 0.6F : 1.0F);
    const StereoPattern expected =
        make_scene(background_motion / 2, object_motion / 2, fade ? 0.8F : 1.0F);
    auto game_motion = create_and_upload_game_motion_field(
        fixture, width, height, [&](UINT, UINT x, UINT y) {
            const int ox = static_cast<int>(x) - object_motion;
            const bool object = static_cast<int>(y) >= object_top &&
                static_cast<int>(y) < object_bottom && ox >= object_left &&
                ox < object_left + object_width;
            return std::array<float, 2>{
                static_cast<float>(-(object && !overlay ? object_motion : background_motion)), 0.0F};
        });
    std::array<ComPtr<ID3D12Resource>, 2> sources{
        create_source_texture(fixture, width, height),
        create_source_texture(fixture, width, height)};
    std::array<ComPtr<ID3D12Resource>, 2> current_destinations{
        create_source_texture(fixture, width, height),
        create_source_texture(fixture, width, height)};
    std::array<ComPtr<ID3D12Resource>, 1> synthetic_destinations{
        create_source_texture(fixture, width, height)};
    upload_pattern(fixture, sources[0].Get(), previous);
    upload_pattern(fixture, sources[1].Get(), current);
    std::array<ID3D12Resource*, 2> source_pointers{sources[0].Get(), sources[1].Get()};
    std::array<ID3D12Resource*, 2> current_pointers{
        current_destinations[0].Get(), current_destinations[1].Get()};
    std::array<ID3D12Resource*, 1> synthetic_pointers{synthetic_destinations[0].Get()};
    auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
    require(operation_succeeded(history->initialize(fixture.device(), fixture.queue(),
                source_pointers, D3D12_RESOURCE_STATE_RENDER_TARGET)),
        "occlusion history initialization failed");
    xrfg::D3D12FrameSynthesizer synthesizer;
    require(operation_succeeded(synthesizer.initialize(fixture.device(), fixture.queue(),
                history, current_pointers, synthetic_pointers, kFormat,
                D3D12_RESOURCE_STATE_RENDER_TARGET, xrfg::D3D12OpticalFlowBackend::fidelity_fx)),
        "occlusion synthesizer initialization failed");
    const auto guides = [&](std::uint64_t serial) {
        auto set = std::make_shared<xrfg::DlssMotionVectorSet>();
        set->eye_count = kEyeCount;
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            auto f = std::make_shared<xrfg::DlssMotionVectorFrame>();
            f->stream = 311 + eye;
            f->epoch = 3;
            f->serial = serial;
            f->previous_serial = serial - 1;
            f->motion_vectors = game_motion;
            f->producer_queue = fixture.queue();
            f->output_width = f->motion_width = width;
            f->output_height = f->motion_height = height;
            f->motion_slice = f->output_slice = eye;
            f->resource_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            set->eyes[eye] = f;
        }
        return set;
    };
    const ReprojectionViews views = make_reprojection_views();
    xrfg::D3D12HistoryCaptureTicket capture_a{}, capture_b{};
    require(operation_succeeded(history->capture(0, &capture_a)) &&
            operation_succeeded(history->commit(capture_a)),
        "occlusion capture A failed");
    xrfg::D3D12FrameSynthesisTicket prime{}, pair{};
    require(operation_succeeded(synthesizer.submit_prime(capture_a, views, 0, &prime, guides(1))),
        "occlusion prime failed");
    require_frame_start_gate(synthesizer, "occlusion frame-start gate");
    require(operation_succeeded(history->capture(1, &capture_b)) &&
            operation_succeeded(history->commit(capture_b)),
        "occlusion capture B failed");
    require(operation_succeeded(synthesizer.submit_pair(capture_b, views, views, 0, 1, &pair,
                std::nullopt, guides(2))),
        "occlusion pair failed");
    fixture.execute_and_wait([](ID3D12GraphicsCommandList*) {});
    const StereoPattern actual = readback_pattern(fixture, synthetic_destinations[0].Get(),
        D3D12_RESOURCE_STATE_RENDER_TARGET);
    // The bands either side of each edge of the object at the midpoint.
    const int left = object_left + object_motion / 2, right = left + object_width;
    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        double total = 0;
        std::size_t count = 0;
        for (int y = object_top + 2; y < object_bottom - 2; ++y) {
            for (int x = 0; x < static_cast<int>(width); ++x) {
                // The overlay is measured whole, the fade everywhere.
                if (fade ? x < 16 || x >= static_cast<int>(width) - 16
                    : overlay ? x < left - 2 || x >= right + 2
                              : std::abs(x - left) >= 12 && std::abs(x - right) >= 12) continue;
                const std::size_t offset =
                    (static_cast<std::size_t>(y) * width + static_cast<UINT>(x)) * kBytesPerPixel;
                for (UINT c = 0; c < 3; ++c, ++count) {
                    total += std::abs(static_cast<int>(actual[eye][offset + c]) -
                                      static_cast<int>(expected[eye][offset + c]));
                }
            }
        }
        const double edge_error = total / static_cast<double>(count);
        std::cout << "DLSS " << (fade ? "fade" : overlay ? "overlay" : "occlusion") << " eye=" << eye
                  << " edge_mae=" << edge_error << '\n';
        // 0.68, 6.9 and 0.08 here. The same-pixel blend this replaced
        // measured 24.6, 31.6 and 45.7 (it does not follow the motion).
        require(edge_error <= (fade ? 1.0 : overlay ? 12.0 : 2.0),
            "DLSS vectors showed the wrong frame around a moving edge for eye " +
                std::to_string(eye) + ": " + std::to_string(edge_error));
    }
    require(operation_succeeded(synthesizer.wait_for_idle()), "occlusion final drain failed");
    require(operation_succeeded(history->invalidate()), "occlusion history invalidate failed");
}

void test_rotation_aware_synthesis_beats_uncompensated_flow(
    D3D12WarpFixture& fixture,
    xrfg::D3D12OpticalFlowBackend backend =
        xrfg::D3D12OpticalFlowBackend::fidelity_fx,
    xrfg::D3D12NvidiaOpticalFlowOptions nvidia_options = {}) {
    constexpr UINT kRotationWidth = 160;
    constexpr UINT kRotationHeight = 80;
    constexpr UINT kEvaluationMargin = 20;
    constexpr float kYawRadians = 0.2094395102393195F;

    const ReprojectionViews views_a = make_reprojection_views(0.0F);
    const ReprojectionViews views_b = make_reprojection_views(kYawRadians);
    const ReprojectionViews identity_views = make_reprojection_views(0.0F);
    const StereoPattern previous =
        ray_direction_pattern(kRotationWidth, kRotationHeight, views_a);
    const StereoPattern current =
        ray_direction_pattern(kRotationWidth, kRotationHeight, views_b);
    const StereoPattern same_pixel_blend = midpoint_pattern(previous, current);

    const auto synthesize = [&](const char* label,
                                const ReprojectionViews& source_views_a,
                                const ReprojectionViews& source_views_b,
                                const ReprojectionViews& target_views,
                                const StereoPattern& input_previous,
                                const StereoPattern& input_current,
                                std::shared_ptr<const xrfg::DlssMotionVectorSet> motion_a = {},
                                std::shared_ptr<const xrfg::DlssMotionVectorSet> motion_b = {}, bool r19 = false) {
        std::array<ComPtr<ID3D12Resource>, 2> sources{
            create_source_texture(fixture, kRotationWidth, kRotationHeight),
            create_source_texture(fixture, kRotationWidth, kRotationHeight),
        };
        std::array<ComPtr<ID3D12Resource>, 2> current_destinations{
            create_source_texture(fixture, kRotationWidth, kRotationHeight),
            create_source_texture(fixture, kRotationWidth, kRotationHeight),
        };
        std::array<ComPtr<ID3D12Resource>, 1> synthetic_destinations{
            create_source_texture(fixture, kRotationWidth, kRotationHeight),
        };
        std::array<ID3D12Resource*, 2> source_pointers{
            sources[0].Get(),
            sources[1].Get(),
        };
        std::array<ID3D12Resource*, 2> current_destination_pointers{
            current_destinations[0].Get(),
            current_destinations[1].Get(),
        };
        std::array<ID3D12Resource*, 1> synthetic_destination_pointers{
            synthetic_destinations[0].Get(),
        };
        upload_pattern(fixture, sources[0].Get(), input_previous);
        upload_pattern(fixture, sources[1].Get(), input_current);

        auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
        require(
            operation_succeeded(history->initialize(
                fixture.device(),
                fixture.queue(),
                std::span<ID3D12Resource* const>(
                    source_pointers.data(),
                    source_pointers.size()),
                D3D12_RESOURCE_STATE_RENDER_TARGET)),
            std::string(label) + " history initialization failed");
        xrfg::D3D12FrameSynthesizer synthesizer;
        require(
            operation_succeeded(synthesizer.initialize(
                fixture.device(),
                fixture.queue(),
                history,
                std::span<ID3D12Resource* const>(
                    current_destination_pointers.data(),
                    current_destination_pointers.size()),
                std::span<ID3D12Resource* const>(
                    synthetic_destination_pointers.data(),
                    synthetic_destination_pointers.size()),
                kFormat,
                D3D12_RESOURCE_STATE_RENDER_TARGET,
                backend,
                nvidia_options)),
            std::string(label) + " synthesizer initialization failed");

        xrfg::D3D12HistoryCaptureTicket capture_a{};
        require(
            operation_succeeded(history->capture(0, &capture_a)) &&
                operation_succeeded(history->commit(capture_a)),
            std::string(label) + " capture A failed");
        xrfg::D3D12FrameSynthesisTicket prime{};
        require(
            operation_succeeded(synthesizer.submit_prime(
                capture_a,
                source_views_a,
                0,
                &prime,
                std::move(motion_a))),
            std::string(label) + " prime submission failed");
        require_frame_start_gate(synthesizer, "rotation frame-start gate");

        xrfg::D3D12HistoryCaptureTicket capture_b{};
        require(
            operation_succeeded(history->capture(1, &capture_b)) &&
                operation_succeeded(history->commit(capture_b)),
            std::string(label) + " capture B failed");
        xrfg::D3D12FrameSynthesisTicket pair{};
        require(
            operation_succeeded(synthesizer.submit_pair(
                capture_b,
                source_views_b,
                target_views,
                0,
                1,
                &pair,
                std::nullopt,
                std::move(motion_b), false, 0.5F, {}, std::nullopt, r19)),
            std::string(label) + " pair submission failed");
        require(
            pair.previous_serial == capture_a.serial &&
                pair.current_serial == capture_b.serial,
            std::string(label) + " pair chronology is incorrect");
        require(
            operation_succeeded(synthesizer.wait_for_idle()),
            std::string(label) + " synthesis drain failed");

        const StereoPattern actual_current = readback_pattern(
            fixture,
            current_destinations[1].Get(),
            D3D12_RESOURCE_STATE_RENDER_TARGET);
        const StereoPattern actual_synthetic = readback_pattern(
            fixture,
            synthetic_destinations[0].Get(),
            D3D12_RESOURCE_STATE_RENDER_TARGET);
        require(
            actual_current == input_current,
            std::string(label) + " current output is not a bit-exact copy of B");
        require_source_is_render_target(fixture, sources[0].Get());
        require_source_is_render_target(fixture, sources[1].Get());
        require(
            operation_succeeded(history->invalidate()),
            std::string(label) + " history invalidate failed");
        return actual_synthetic;
    };

    const auto validate_cropped_viewport = [&] {
        constexpr xrfg::D3D12ImageRect kCroppedRect{16, 20, 128, 40};
        ReprojectionViews cropped_views_a = make_reprojection_views(0.0F);
        ReprojectionViews cropped_views_b = make_reprojection_views(kYawRadians);
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            cropped_views_a[eye].image_rect = kCroppedRect;
            cropped_views_b[eye].image_rect = kCroppedRect;
        }
        const StereoPattern cropped_previous = ray_direction_pattern(
            kRotationWidth, kRotationHeight, cropped_views_a);
        const StereoPattern cropped_current = ray_direction_pattern(
            kRotationWidth, kRotationHeight, cropped_views_b);
        const StereoPattern cropped_synthetic = synthesize(
            "cropped rotation-aware",
            cropped_views_a,
            cropped_views_b,
            cropped_views_b,
            cropped_previous,
            cropped_current);
        for (UINT eye = 0; eye < kEyeCount; ++eye) {
            const double cropped_error = mean_absolute_rgb_error_rect(
                cropped_synthetic,
                cropped_current,
                kRotationWidth,
                eye,
                kCroppedRect,
                8);
            std::cout << "cropped rotation eye=" << eye
                      << " aware_mae=" << cropped_error << '\n';
            require(
                cropped_error <= 1.0,
                "cropped viewport camera mapping is inaccurate for eye " +
                    std::to_string(eye) + ": aware=" +
                    std::to_string(cropped_error));
        }
    };

    const auto views_c=make_reprojection_views(kYawRadians*0.5F);
    const auto expected_c=ray_direction_pattern(kRotationWidth,kRotationHeight,views_c);
    const auto own_camera=synthesize("R19 own camera",views_a,views_b,views_c,previous,current,{}, {},true);
    for (UINT eye=0;eye<kEyeCount;++eye) {
        const auto error=mean_absolute_rgb_error(own_camera,expected_c,kRotationWidth,kRotationHeight,eye,kEvaluationMargin);
        std::cout << "R19 optical camera eye=" << eye << " MAE=" << error << '\n';
        require(error<2.0,"R19 generated pixels do not match submitted target camera");
    }
    if (backend == xrfg::D3D12OpticalFlowBackend::nvidia) {
        validate_cropped_viewport();
        return;
    }

    const StereoPattern rotation_aware = synthesize(
        "rotation-aware",
        views_a,
        views_b,
        views_b,
        previous,
        current);
    ComPtr<ID3D12Resource> zero_game_motion = create_and_upload_game_motion(
        fixture,
        kRotationWidth,
        kRotationHeight,
        {0.0F, 0.0F});
    auto game_frame_a = std::make_shared<xrfg::DlssMotionVectorFrame>();
    game_frame_a->stream = 31;
    game_frame_a->epoch = 1;
    game_frame_a->serial = 1;
    game_frame_a->motion_vectors = zero_game_motion;
    game_frame_a->producer_queue = fixture.queue();
    game_frame_a->output_width = kRotationWidth;
    game_frame_a->output_height = kRotationHeight;
    game_frame_a->motion_width = kRotationWidth;
    game_frame_a->motion_height = kRotationHeight;
    game_frame_a->resource_state = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    auto game_frame_b = std::make_shared<xrfg::DlssMotionVectorFrame>(*game_frame_a);
    game_frame_b->previous_serial = 1;
    game_frame_b->serial = 2;
    auto game_frame_a_right = std::make_shared<xrfg::DlssMotionVectorFrame>(*game_frame_a);
    game_frame_a_right->stream = 32;
    game_frame_a_right->motion_slice = 1;
    auto game_frame_b_right = std::make_shared<xrfg::DlssMotionVectorFrame>(*game_frame_b);
    game_frame_b_right->stream = 32;
    game_frame_b_right->motion_slice = 1;
    auto game_set_a = std::make_shared<xrfg::DlssMotionVectorSet>();
    game_set_a->eye_count = kEyeCount;
    game_set_a->eyes = {game_frame_a, game_frame_a_right};
    auto game_set_b = std::make_shared<xrfg::DlssMotionVectorSet>();
    game_set_b->eye_count = kEyeCount;
    game_set_b->eyes = {game_frame_b, game_frame_b_right};
    const StereoPattern game_pose_separated = synthesize(
        "DLSS head-pose separation",
        views_a,
        views_b,
        views_b,
        previous,
        current,
        game_set_a,
        game_set_b);
    const auto game_own_camera=synthesize("R19 game camera",views_a,views_b,views_c,previous,current,game_set_a,game_set_b,true);
    for (UINT eye=0;eye<kEyeCount;++eye)
        require(mean_absolute_rgb_error(game_own_camera,expected_c,kRotationWidth,kRotationHeight,eye,kEvaluationMargin)<2.0,
            "R19 game vector pixels do not match target camera");
    const StereoPattern uncompensated = synthesize(
        "uncompensated-flow baseline",
        identity_views,
        identity_views,
        identity_views,
        previous,
        current);

    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        const double aware_error = mean_absolute_rgb_error(
            rotation_aware,
            current,
            kRotationWidth,
            kRotationHeight,
            eye,
            kEvaluationMargin);
        const double uncompensated_error = mean_absolute_rgb_error(
            uncompensated,
            current,
            kRotationWidth,
            kRotationHeight,
            eye,
            kEvaluationMargin);
        const double blend_error = mean_absolute_rgb_error(
            same_pixel_blend,
            current,
            kRotationWidth,
            kRotationHeight,
            eye,
            kEvaluationMargin);
        const double previous_error = mean_absolute_rgb_error(
            previous,
            current,
            kRotationWidth,
            kRotationHeight,
            eye,
            kEvaluationMargin);
        const double game_pose_error = mean_absolute_rgb_error(
            game_pose_separated,
            current,
            kRotationWidth,
            kRotationHeight,
            eye,
            kEvaluationMargin);
        double uncovered_total = 0.0;
        std::size_t uncovered_samples = 0;
        for (UINT y = 0; y < kRotationHeight; ++y) {
            for (UINT x = 0; x < kRotationWidth; ++x) {
                if (target_pixel_maps_to_source(
                        views_a[eye],
                        views_b[eye],
                        kRotationWidth,
                        kRotationHeight,
                        x,
                        y)) {
                    continue;
                }
                const std::size_t offset =
                    (static_cast<std::size_t>(y) * kRotationWidth + x) *
                    kBytesPerPixel;
                for (UINT channel = 0; channel < 3; ++channel) {
                    uncovered_total += std::abs(
                        static_cast<int>(rotation_aware[eye][offset + channel]) -
                        static_cast<int>(current[eye][offset + channel]));
                    ++uncovered_samples;
                }
            }
        }
        require(uncovered_samples != 0, "rotation fixture has no uncovered target edge");
        const double uncovered_error =
            uncovered_total / static_cast<double>(uncovered_samples);
        std::cout << "rotation eye=" << eye
                  << " aware_mae=" << aware_error
                  << " game_pose_mae=" << game_pose_error
                  << " uncompensated_flow_mae=" << uncompensated_error
                  << " blend_mae=" << blend_error
                  << " previous_mae=" << previous_error
                  << " uncovered_mae=" << uncovered_error << '\n';
        require(
            aware_error < uncompensated_error * 0.35 &&
                aware_error < blend_error * 0.35 &&
                aware_error < previous_error * 0.25 &&
                uncovered_error <= 0.5,
            "rotation-aware synthesis does not materially beat uncompensated flow for eye " +
                std::to_string(eye) + ": aware=" + std::to_string(aware_error) +
                " uncompensated=" + std::to_string(uncompensated_error) +
                " uncovered=" + std::to_string(uncovered_error));
        require(
            game_pose_error <= 1.0,
            "DLSS game vectors incorrectly included OpenXR head-pose subtraction for eye " +
                std::to_string(eye) + ": game_pose=" +
                std::to_string(game_pose_error));
    }

    validate_cropped_viewport();
}

void test_double_wide_single_slice_views(
    D3D12WarpFixture& fixture,
    xrfg::D3D12OpticalFlowBackend backend =
        xrfg::D3D12OpticalFlowBackend::fidelity_fx,
    xrfg::D3D12NvidiaOpticalFlowOptions nvidia_options = {}) {
    constexpr UINT kHalfWidth = 64;
    constexpr UINT kDoubleWidth = kHalfWidth * 2U;
    constexpr UINT kDoubleHeight = 64;

    std::array<ComPtr<ID3D12Resource>, 2> sources{
        create_single_slice_texture(fixture, kDoubleWidth, kDoubleHeight),
        create_single_slice_texture(fixture, kDoubleWidth, kDoubleHeight),
    };
    std::array<ComPtr<ID3D12Resource>, 2> current_destinations{
        create_single_slice_texture(fixture, kDoubleWidth, kDoubleHeight),
        create_single_slice_texture(fixture, kDoubleWidth, kDoubleHeight),
    };
    std::array<ComPtr<ID3D12Resource>, 1> synthetic_destinations{
        create_single_slice_texture(fixture, kDoubleWidth, kDoubleHeight),
    };
    clear_double_wide_pattern(
        fixture, sources[0].Get(), kHalfWidth, kDoubleHeight);
    clear_double_wide_pattern(
        fixture, sources[1].Get(), kHalfWidth, kDoubleHeight);

    std::array<ID3D12Resource*, 2> source_pointers{
        sources[0].Get(), sources[1].Get()};
    std::array<ID3D12Resource*, 2> current_pointers{
        current_destinations[0].Get(), current_destinations[1].Get()};
    std::array<ID3D12Resource*, 1> synthetic_pointers{
        synthetic_destinations[0].Get()};

    auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
    require(
        operation_succeeded(history->initialize(
            fixture.device(),
            fixture.queue(),
            std::span<ID3D12Resource* const>(
                source_pointers.data(), source_pointers.size()),
            D3D12_RESOURCE_STATE_RENDER_TARGET)),
        "double-wide history initialization failed");
    xrfg::D3D12FrameSynthesizer synthesizer;
    require(
        operation_succeeded(synthesizer.initialize(
            fixture.device(),
            fixture.queue(),
            history,
            std::span<ID3D12Resource* const>(
                current_pointers.data(), current_pointers.size()),
            std::span<ID3D12Resource* const>(
                synthetic_pointers.data(), synthetic_pointers.size()),
            kFormat,
            D3D12_RESOURCE_STATE_RENDER_TARGET,
            backend,
            nvidia_options)),
        "double-wide synthesizer initialization failed");

    ReprojectionViews views = make_reprojection_views();
    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        views[eye].image_rect = {
            eye * kHalfWidth, 0, kHalfWidth, kDoubleHeight};
        views[eye].array_slice = 0;
    }

    xrfg::D3D12HistoryCaptureTicket capture{};
    require(
        operation_succeeded(history->capture(0, &capture)) &&
            operation_succeeded(history->commit(capture)),
        "double-wide capture failed");
    xrfg::D3D12FrameSynthesisTicket prime{};
    require(
        operation_succeeded(synthesizer.submit_prime(
            capture, views, 0, &prime)),
        "double-wide prime failed");
    require_frame_start_gate(synthesizer, "embedded test frame-start gate");
    xrfg::D3D12FrameSynthesisTicket repeated{};
    require(
        operation_succeeded(synthesizer.submit_pair(
            capture, views, views, 0, 1, &repeated)),
        "double-wide repeated pair failed");
    const auto validate_pattern = [&](ID3D12Resource* resource,
                                      const char* label,
                                      double maximum_mae) {
        const std::vector<std::uint8_t> pixels = readback_single_slice(
            fixture, resource, D3D12_RESOURCE_STATE_RENDER_TARGET);
        double total_error = 0.0;
        std::size_t sample_count = 0;
        for (UINT y = 0; y < kDoubleHeight; ++y) {
            for (UINT x = 0; x < kDoubleWidth; ++x) {
                const std::size_t offset =
                    (static_cast<std::size_t>(y) * kDoubleWidth + x) *
                    kBytesPerPixel;
                const RgbaBytes expected = x < kHalfWidth
                    ? RgbaBytes{255, 0, 0, 255}
                    : RgbaBytes{0, 0, 255, 255};
                for (UINT channel = 0; channel < 3; ++channel) {
                    total_error += std::abs(
                        static_cast<int>(pixels[offset + channel]) -
                        static_cast<int>(expected[channel]));
                    ++sample_count;
                }
            }
        }
        const double mae = total_error / static_cast<double>(sample_count);
        if (maximum_mae > 0.0) {
            std::cout << label << " mae=" << mae << '\n';
        }
        require(
            mae <= maximum_mae,
            std::string(label) +
                " does not preserve both single-slice eye viewports: mae=" +
                std::to_string(mae));
    };
    validate_pattern(
        current_destinations[1].Get(), "double-wide current output", 0.0);
    validate_pattern(
        synthetic_destinations[0].Get(), "double-wide synthetic output", 0.0);

    xrfg::D3D12HistoryCaptureTicket advanced_capture{};
    require(
        operation_succeeded(history->capture(1, &advanced_capture)) &&
            operation_succeeded(history->commit(advanced_capture)),
        "double-wide advancing capture failed");
    xrfg::D3D12FrameSynthesisTicket advanced_pair{};
    const HRESULT advanced_pair_result = synthesizer.submit_pair(
        advanced_capture, views, views, 0, 0, &advanced_pair);
    require(
        operation_succeeded(advanced_pair_result),
        "double-wide advancing pair failed with HRESULT " +
            std::to_string(static_cast<std::int32_t>(advanced_pair_result)));
    require(
        operation_succeeded(synthesizer.wait_for_idle()),
        "double-wide advancing synthesis drain failed");
    validate_pattern(
        current_destinations[0].Get(),
        "double-wide advancing current output",
        0.0);
    validate_pattern(
        synthetic_destinations[0].Get(),
        "double-wide advancing synthetic output",
        backend == xrfg::D3D12OpticalFlowBackend::nvidia ? 2.0 : 0.0);
    require(
        operation_succeeded(history->invalidate()),
        "double-wide history invalidate failed");
}

#include "nvidia_fast_patterns.inc"
#include "cinema_color_contract.inc"

// Static encoded grey must not brighten only on the generated frame. A
// typeless resource is deliberate: the XR negotiated view, not GetDesc(),
// determines whether texture sampling must decode sRGB.
void test_srgb_synthesis_preserves_brightness(
    D3D12WarpFixture& fixture,
    xrfg::D3D12OpticalFlowBackend backend = xrfg::D3D12OpticalFlowBackend::fidelity_fx) {
    constexpr UINT width = 256, height = 128;
    constexpr DXGI_FORMAT storage = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    auto a = create_source_texture(fixture, width, height, storage);
    auto b = create_source_texture(fixture, width, height, storage);
    auto real_a = create_source_texture(fixture, width, height, storage);
    auto real_b = create_source_texture(fixture, width, height, storage);
    auto synthetic = create_source_texture(fixture, width, height, storage);
    std::array<ID3D12Resource*, 2> sources{a.Get(), b.Get()};
    std::array<ID3D12Resource*, 2> real{real_a.Get(), real_b.Get()};
    std::array<ID3D12Resource*, 1> generated{synthetic.Get()};
    StereoPattern pattern = translated_motion_pattern(width, height, {0, 0});
    for (auto& eye : pattern)
        for (std::size_t i = 0; i < eye.size(); ++i)
            eye[i] = (i % 4 == 3) ? 255 : 128;
    upload_pattern(fixture, a.Get(), pattern);
    upload_pattern(fixture, b.Get(), pattern);
    auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
    require(operation_succeeded(history->initialize(fixture.device(), fixture.queue(),
        sources, D3D12_RESOURCE_STATE_RENDER_TARGET)), "sRGB history init failed");
    xrfg::D3D12FrameSynthesizer synth;
    require(operation_succeeded(synth.initialize(fixture.device(), fixture.queue(),
        history, real, generated, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,
        D3D12_RESOURCE_STATE_RENDER_TARGET, backend)), "sRGB synthesis init failed");
    const auto views = make_reprojection_views();
    xrfg::D3D12HistoryCaptureTicket ca{}, cb{};
    xrfg::D3D12FrameSynthesisTicket prime{}, pair{};
    require(operation_succeeded(history->capture(0, &ca)) &&
        operation_succeeded(history->commit(ca)) &&
        operation_succeeded(synth.submit_prime(ca, views, 0, &prime)), "sRGB prime failed");
    require_frame_start_gate(synth, "sRGB frame-start gate");
    require(operation_succeeded(history->capture(1, &cb)) &&
        operation_succeeded(history->commit(cb)) &&
        operation_succeeded(synth.submit_pair(cb, views, views, 0, 1, &pair)), "sRGB pair failed");
    const auto actual = readback_pattern(fixture, synthetic.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
    const auto real_output = readback_pattern(fixture, real_b.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
    require(real_output == pattern, "sRGB real frame changed");
    for (UINT eye = 0; eye < kEyeCount; ++eye) {
        const auto error = mean_absolute_rgb_error(actual, pattern, width, height, eye, 16);
        std::cout << "sRGB synthetic brightness error eye=" << eye << " MAE=" << error << '\n';
        require(error <= 1.0, "synthetic sRGB brightness differs from real frame");
    }
}

void test_hdr_swapchain_formats(D3D12WarpFixture& fixture) {
    constexpr UINT width = 256, height = 128;
    const auto views = make_reprojection_views();
    const auto run_case = [&](DXGI_FORMAT storage_format, DXGI_FORMAT view_format, const char* label) {
        auto a = create_source_texture(fixture, width, height, storage_format);
        auto b = create_source_texture(fixture, width, height, storage_format);
        auto real_a = create_source_texture(fixture, width, height, storage_format);
        auto real_b = create_source_texture(fixture, width, height, storage_format);
        auto synthetic = create_source_texture(fixture, width, height, storage_format);
        std::array<ID3D12Resource*, 2> sources{a.Get(), b.Get()};
        std::array<ID3D12Resource*, 2> real{real_a.Get(), real_b.Get()};
        std::array<ID3D12Resource*, 1> generated{synthetic.Get()};

        auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
        require(operation_succeeded(history->initialize(fixture.device(), fixture.queue(),
            sources, D3D12_RESOURCE_STATE_RENDER_TARGET)),
            std::string(label) + ": history init failed");
        xrfg::D3D12FrameSynthesizer synth;
        require(operation_succeeded(synth.initialize(fixture.device(), fixture.queue(),
            history, real, generated, view_format,
            D3D12_RESOURCE_STATE_RENDER_TARGET, xrfg::D3D12OpticalFlowBackend::fidelity_fx)),
            std::string(label) + ": synthesizer init failed");

        xrfg::D3D12HistoryCaptureTicket ca{}, cb{};
        xrfg::D3D12FrameSynthesisTicket prime{}, pair{};
        require(operation_succeeded(history->capture(0, &ca)) &&
            operation_succeeded(history->commit(ca)) &&
            operation_succeeded(synth.submit_prime(ca, views, 0, &prime)),
            std::string(label) + ": prime failed");
        require_frame_start_gate(synth, std::string(label) + " prime gate");
        require(operation_succeeded(history->capture(1, &cb)) &&
            operation_succeeded(history->commit(cb)) &&
            operation_succeeded(synth.submit_pair(cb, views, views, 0, 1, &pair)),
            std::string(label) + ": pair failed");
        require_hresult(synth.wait_for_idle(), (std::string(label) + " idle drain").c_str());
        require_hresult(history->invalidate(), (std::string(label) + " history invalidate").c_str());
    };

    run_case(DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_FLOAT, "R16G16B16A16_TYPELESS/FLOAT");
    run_case(DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, "R16G16B16A16_FLOAT/FLOAT");
    run_case(DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UNORM, "R10G10B10A2_TYPELESS/UNORM");

    // Verify mismatched storage/view format is still rejected with E_INVALIDARG.
    auto a = create_source_texture(fixture, width, height, DXGI_FORMAT_R16G16B16A16_TYPELESS);
    auto b = create_source_texture(fixture, width, height, DXGI_FORMAT_R16G16B16A16_TYPELESS);
    auto real_a = create_source_texture(fixture, width, height, DXGI_FORMAT_R16G16B16A16_TYPELESS);
    auto real_b = create_source_texture(fixture, width, height, DXGI_FORMAT_R16G16B16A16_TYPELESS);
    auto synthetic = create_source_texture(fixture, width, height, DXGI_FORMAT_R16G16B16A16_TYPELESS);
    std::array<ID3D12Resource*, 2> sources{a.Get(), b.Get()};
    std::array<ID3D12Resource*, 2> real{real_a.Get(), real_b.Get()};
    std::array<ID3D12Resource*, 1> generated{synthetic.Get()};
    auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
    require(operation_succeeded(history->initialize(fixture.device(), fixture.queue(),
        sources, D3D12_RESOURCE_STATE_RENDER_TARGET)), "mismatch history init failed");
    xrfg::D3D12FrameSynthesizer mismatch;
    require(mismatch.initialize(fixture.device(), fixture.queue(), history, real, generated,
        DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_STATE_RENDER_TARGET,
        xrfg::D3D12OpticalFlowBackend::fidelity_fx) == E_INVALIDARG,
        "mismatched R16G16B16A16_TYPELESS / R8G8B8A8_UNORM was not rejected with E_INVALIDARG");
    fixture.require_no_debug_errors();
}


static void await_rife_model(xrfg::D3D12FrameSynthesizer& synth,xrfg::D3D12SwapchainHistory& history,
    const ReprojectionViews& views,xrfg::D3D12HistoryCaptureTicket& ca,xrfg::D3D12HistoryCaptureTicket& cb,
    xrfg::D3D12FrameSynthesisTicket& pair,float fraction=.5F,std::optional<xrfg::D3D12ExtraSynthetic> extra={}) {
    const auto deadline=GetTickCount64()+15000;bool warming=false;
    while(pair.native_result&&pair.native_result->resolve()==0&&pair.native_result->skip==6&&GetTickCount64()<deadline){
        warming=true;Sleep(20);require_frame_start_gate(synth,"model warm-up gate");
        require_hresult(history.capture(1,&cb),"model warm-up capture");require_hresult(history.commit(cb),"model warm-up commit");
        require_hresult(synth.submit_pair(cb,views,views,0,1,&pair,{}, {},false,fraction,{},extra),"model warm-up submit");
        require_hresult(synth.wait_for_previous_submission(1000),"model warm-up receipt");
    }
    require(!pair.native_result||pair.native_result->resolve()!=0,"prepared model did not become resident");
    if(!warming)return;
    const auto discard_timing=[&]{xrfg::D3D12NvidiaGpuTiming unused{};while(synth.consume_nvidia_gpu_timing(&unused)==S_OK){}};
    discard_timing();
    // Re-establish the controlled A->B interval after warm-up repetitions, so
    // real timing, fractional ordering and temporal-image checks remain valid.
    require_frame_start_gate(synth,"warm A gate");require_hresult(history.capture(0,&ca),"warm A capture");require_hresult(history.commit(ca),"warm A commit");
    require_hresult(synth.submit_pair(ca,views,views,0,0,&pair,{}, {},false,fraction,{},extra),"warm A interval");
    require_hresult(synth.wait_for_previous_submission(1000),"warm A done");
    discard_timing();
    require_frame_start_gate(synth,"warm B gate");require_hresult(history.capture(1,&cb),"warm B capture");require_hresult(history.commit(cb),"warm B commit");
    require_hresult(synth.submit_pair(cb,views,views,0,1,&pair,{}, {},false,fraction,{},extra),"warm measured interval");
    require_hresult(synth.wait_for_previous_submission(1000),"warm measured done");
}

void test_rife_stereo(D3D12WarpFixture& fixture,int model,UINT width=256,UINT height=128,
    xrfg::D3D12NvidiaInputScale scale=xrfg::D3D12NvidiaInputScale::full,bool detail=false,bool asynchronous=false) {
    auto a=create_source_texture(fixture,width,height),b=create_source_texture(fixture,width,height);
    auto real_a=create_source_texture(fixture,width,height),real_b=create_source_texture(fixture,width,height);
    auto synthetic=create_source_texture(fixture,width,height);
    StereoPattern pattern=translated_motion_pattern(width,height,{0,0});
    for(UINT eye=0;eye<2;++eye)for(std::size_t i=0;i<pattern[eye].size();++i)
        pattern[eye][i]=i%4==3?255:static_cast<std::uint8_t>(eye? (i%4==0?35:140):(i%4==0?170:55));
    if(detail)for(UINT eye=0;eye<2;++eye)for(UINT y=0;y<height;++y)for(UINT x=0;x<width;++x){
        const auto v=static_cast<std::uint8_t>(((x+y+eye)%2)?220:35);
        for(UINT c=0;c<3;++c)pattern[eye][(y*width+x)*4+c]=v;
    }
    upload_pattern(fixture,a.Get(),pattern);upload_pattern(fixture,b.Get(),pattern);
    std::array<ID3D12Resource*,2> inputs{a.Get(),b.Get()},real{real_a.Get(),real_b.Get()};
    std::array<ID3D12Resource*,1> generated{synthetic.Get()};
    auto history=std::make_shared<xrfg::D3D12SwapchainHistory>();
    require_hresult(history->initialize(fixture.device(),fixture.queue(),inputs,D3D12_RESOURCE_STATE_RENDER_TARGET),"RIFE history");
    xrfg::D3D12NvidiaOpticalFlowOptions options{};options.rife_model=model;options.input_scale=scale;
    options.rife_async=asynchronous;
    ComPtr<ID3D12CommandQueue> background;
    if(asynchronous){D3D12_COMMAND_QUEUE_DESC desc{};desc.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;
        require_hresult(fixture.device()->CreateCommandQueue(&desc,IID_PPV_ARGS(&background)),"RIFE background queue");}
    auto* synthesis_queue=asynchronous?background.Get():fixture.queue();
    xrfg::D3D12FrameSynthesizer synth;
    require_hresult(synth.initialize(fixture.device(),synthesis_queue,history,real,generated,kFormat,
        D3D12_RESOURCE_STATE_RENDER_TARGET,xrfg::D3D12OpticalFlowBackend::nvidia,options,true),"RIFE initialize");
    const auto views=make_reprojection_views();
    xrfg::D3D12HistoryCaptureTicket ca{},cb{};xrfg::D3D12FrameSynthesisTicket prime{},pair{};
    require_hresult(history->capture(0,&ca),"RIFE capture A");require_hresult(history->commit(ca),"RIFE commit A");
    require_hresult(synth.submit_prime(ca,views,0,&prime),"RIFE prime");require_frame_start_gate(synth,"RIFE prime gate");
    ComPtr<ID3D12Fence> blocked;
    std::thread unblock;
    if(asynchronous){
        require_hresult(fixture.device()->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&blocked)),"RIFE delayed producer fence");
        require_hresult(fixture.queue()->Wait(blocked.Get(),1),"RIFE delayed producer");
        unblock=std::thread([blocked]{std::this_thread::sleep_for(std::chrono::milliseconds(250));blocked->Signal(1);});
    }
    require_hresult(history->capture(1,&cb),"RIFE capture B");require_hresult(history->commit(cb),"RIFE commit B");
    xrfg::rife_memory_for_adapter(fixture.device()->GetAdapterLuid(),true);
    const auto begin=std::chrono::steady_clock::now();
    const auto hr=synth.submit_pair(cb,views,views,0,1,&pair);
    const auto elapsed=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-begin).count();
    const bool pending=SUCCEEDED(hr) && synth.ticket_available(pair)==S_FALSE;
    if(unblock.joinable())unblock.join(); // release before all assertions/destructors
    fixture.require_no_debug_errors();require_hresult(hr,"RIFE pair");
    if(asynchronous){
        std::cout<<"RIFE async return ms="<<elapsed<<" pending="<<pending<<std::endl;
        require(elapsed<150 && pending,"RIFE submit waited for its delayed input or advertised unfinished GPU work as complete");
    }
    require_hresult(synth.wait_for_previous_submission(30000),"RIFE exact completion");
    await_rife_model(synth,*history,views,ca,cb,pair);
    if(asynchronous){
        require(pair.native_result && pair.native_result->resolve()==1,"RIFE immutable async content receipt");
        const auto memory=xrfg::rife_memory_for_adapter(fixture.device()->GetAdapterLuid(),false);
        if(xrfg::rife_execution_status().vulkan)require(memory.active&&!memory.valid,"Vulkan must not fabricate CUDA/Torch memory telemetry");
        else require(memory.active && memory.valid && memory.process_id && memory.private_bytes>=memory.reserved_bytes && memory.reserved_bytes>0,"RIFE private CUDA memory includes Torch exactly once");
        std::cout<<"RIFE worker VRAM="<<memory.private_bytes<<" Torch subset="<<memory.reserved_bytes<<std::endl;
    }
    auto actual=readback_pattern(fixture,synthetic.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET);
    auto real_output=readback_pattern(fixture,real_b.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET);
    require(real_output==pattern,"RIFE must preserve real B bit-exactly");
    for(UINT eye=0;eye<2;++eye){
        auto error=mean_absolute_rgb_error(actual,pattern,width,height,eye,24);
        std::cout<<"RIFE model="<<model<<" eye="<<eye<<" static MAE="<<error<<std::endl;
        if(detail){
            // A one-pixel checkerboard vanishes from quarter/half-resolution
            // RGB inputs. Retained output contrast proves native colour is
            // sampled at composition, rather than upscaling the small RGB.
            double sum=0,square=0;std::uint64_t count=0;
            for(UINT y=24;y<height-24;++y)for(UINT x=24;x<width-24;++x){
                const double v=actual[eye][(y*width+x)*4];sum+=v;square+=v*v;++count;
            }
            const double deviation=std::sqrt(std::max(0.,square/count-(sum/count)*(sum/count)));
            std::cout<<"RIFE retained native one-pixel detail stddev="<<deviation<<std::endl;
            require(deviation>20.,"RIFE native-colour detail collapsed to an upscaled small RGB image");
        }else require(error<3.,"RIFE temporal/static input or eye isolation changed");
    }
    require(pair.synthetics_in_target_camera,"RIFE target-camera receipt");
    xrfg::D3D12NvidiaGpuTiming timing{};
    require(synth.consume_nvidia_gpu_timing(&timing)==S_OK && timing.previous_serial==ca.serial &&
        timing.current_serial==cb.serial && timing.total_microseconds>0 && timing.gpu_end_qpc>timing.gpu_begin_qpc,
        "RIFE timing must cover actual pack, worker inference and output composition");
    std::cout<<"RIFE total generation us="<<timing.total_microseconds<<std::endl;
    // A real temporal change must produce an intermediate, not a disguised B
    // copy. The old anchor remains independent of source resource reuse.
    auto next_pattern=pattern;
    for(auto& eye:next_pattern)for(std::size_t i=0;i<eye.size();++i)if(i%4!=3)eye[i]=static_cast<std::uint8_t>(255-eye[i]);
    upload_pattern(fixture,a.Get(),next_pattern);
    require_frame_start_gate(synth,"RIFE next gate");
    xrfg::D3D12HistoryCaptureTicket cc{};xrfg::D3D12FrameSynthesisTicket next_pair{};
    require_hresult(history->capture(0,&cc),"RIFE C capture");require_hresult(history->commit(cc),"RIFE C commit");
    require_hresult(synth.submit_pair(cc,views,views,0,0,&next_pair),"RIFE changed temporal pair");
    require_hresult(synth.wait_for_previous_submission(30000),"RIFE changed completion");
    actual=readback_pattern(fixture,synthetic.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET);
    require(actual!=next_pattern && actual!=pattern,"RIFE generates intermediate pixels from both temporal inputs");
    real_output=readback_pattern(fixture,real_a.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET);
    require(real_output==next_pattern,"RIFE changed real remains exact");
    require(synth.consume_nvidia_gpu_timing(&timing)==S_OK && timing.current_serial==cc.serial,"RIFE steady interval receipt");
    std::cout<<"RIFE warmed stereo generation us="<<timing.total_microseconds<<std::endl;
    if(!detail){
        xrfg::D3D12FrameSynthesisTicket repeated{};
        require_frame_start_gate(synth,"RIFE repeated gate");
        require_hresult(synth.submit_pair(cc,views,views,0,1,&repeated),"RIFE repeated source");
        require_hresult(synth.wait_for_previous_submission(30000),"RIFE repeat completion");
        auto repeated_real=readback_pattern(fixture,real_b.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET);
        require(repeated_real==next_pattern,"RIFE repeated source copy");
        auto repeated_synthetic=readback_pattern(fixture,synthetic.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET);
        require(repeated_synthetic==next_pattern,"RIFE repeated source reprojection must not depend on an OFA allocation");
        fixture.require_no_debug_errors();
    }
    if(detail){
        std::vector<std::uint64_t> samples;
        for(UINT iteration=0;iteration<5;++iteration){
            require_frame_start_gate(synth,"RIFE warmed gate");
            xrfg::D3D12HistoryCaptureTicket captured{};xrfg::D3D12FrameSynthesisTicket generated_pair{};
            const auto source=iteration%2?0:1;
            require_hresult(history->capture(source,&captured),"RIFE warmed capture");require_hresult(history->commit(captured),"RIFE warmed commit");
            require_hresult(synth.submit_pair(captured,views,views,0,source,&generated_pair),"RIFE warmed pair");
            require_frame_start_gate(synth,"RIFE warmed completion");
            require(synth.consume_nvidia_gpu_timing(&timing)==S_OK,"RIFE warmed timing");samples.push_back(timing.total_microseconds);
        }
        std::cout<<"RIFE_HEADSET model="<<model<<" width="<<width<<" height="<<height<<" scale="<<static_cast<int>(scale)<<" stereo_us=";
        for(auto us:samples)std::cout<<us<<',';std::cout<<std::endl;
    }
    fixture.require_no_debug_errors();
}



void test_rife_multiframe(D3D12WarpFixture& fixture,int model,unsigned factor,bool asynchronous,UINT width=512,UINT height=256,
    xrfg::D3D12NvidiaInputScale grid=xrfg::D3D12NvidiaInputScale::sixth) {
    auto a=create_source_texture(fixture,width,height),b=create_source_texture(fixture,width,height);
    std::array<ComPtr<ID3D12Resource>,2> real{create_source_texture(fixture,width,height),create_source_texture(fixture,width,height)};
    std::array<ComPtr<ID3D12Resource>,3> output;
    std::array<ID3D12Resource*,3> outputs{};
    for(UINT i=0;i<3;++i){output[i]=create_source_texture(fixture,width,height);outputs[i]=output[i].Get();}
    auto pa=translated_motion_pattern(width,height,{0,0}),pb=pa;
    for(UINT eye=0;eye<2;++eye)for(std::size_t j=0;j<pa[eye].size();++j){
        pa[eye][j]=j%4==3?255:40+eye*10;pb[eye][j]=j%4==3?255:200-eye*10;
    }
    upload_pattern(fixture,a.Get(),pa);upload_pattern(fixture,b.Get(),pb);
    std::array<ID3D12Resource*,2> inputs{a.Get(),b.Get()},reals{real[0].Get(),real[1].Get()};
    auto history=std::make_shared<xrfg::D3D12SwapchainHistory>();
    require_hresult(history->initialize(fixture.device(),fixture.queue(),inputs,D3D12_RESOURCE_STATE_RENDER_TARGET),"RIFE multi history");
    ComPtr<ID3D12CommandQueue> queue;
    D3D12_COMMAND_QUEUE_DESC desc{};desc.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;
    require_hresult(fixture.device()->CreateCommandQueue(&desc,IID_PPV_ARGS(&queue)),"RIFE multi queue");
    xrfg::D3D12NvidiaOpticalFlowOptions options{};options.rife_model=model;options.rife_multiplier=factor;
    options.rife_async=asynchronous;options.input_scale=grid;
    xrfg::D3D12FrameSynthesizer synth;
    require_hresult(synth.initialize(fixture.device(),asynchronous?queue.Get():fixture.queue(),history,reals,outputs,kFormat,
        D3D12_RESOURCE_STATE_RENDER_TARGET,xrfg::D3D12OpticalFlowBackend::nvidia,options,true),"RIFE multi init");
    const auto views=make_reprojection_views();xrfg::D3D12HistoryCaptureTicket ca{},cb{};
    xrfg::D3D12FrameSynthesisTicket prime{},pair{};
    require_hresult(history->capture(0,&ca),"RIFE multi A");require_hresult(history->commit(ca),"RIFE multi commit A");
    require_hresult(synth.submit_prime(ca,views,0,&prime),"RIFE multi prime");require_frame_start_gate(synth,"RIFE multi prime done");
    require_hresult(history->capture(1,&cb),"RIFE multi B");require_hresult(history->commit(cb),"RIFE multi commit B");
    xrfg::D3D12ExtraSynthetic extra{1,2.F/factor,views,factor==4?2U:UINT32_MAX,3.F/factor,views};
    auto aliased=extra;aliased.third_destination_index=1;
    require(synth.submit_pair(cb,views,views,0,1,&pair,{}, {},false,1.F/factor,{},aliased)==E_INVALIDARG,"RIFE aliased third output accepted");
    require_hresult(synth.submit_pair(cb,views,views,0,1,&pair,{}, {},false,1.F/factor,{},extra),"RIFE multi pair");
    require_hresult(synth.wait_for_previous_submission(30000),"RIFE multi completion");
    await_rife_model(synth,*history,views,ca,cb,pair,1.F/factor,extra);
    require(readback_pattern(fixture,reals[1],D3D12_RESOURCE_STATE_RENDER_TARGET)==pb,"RIFE multi real B changed");
    std::vector<StereoPattern> generated;
    for(unsigned i=0;i<factor-1;++i){
        generated.push_back(readback_pattern(fixture,outputs[i],D3D12_RESOURCE_STATE_RENDER_TARGET));
        if(asynchronous)require(pair.native_result && pair.native_result->generated(i),"RIFE multi missing output receipt");
        if(i){
            require(generated[i]!=generated[i-1],"RIFE intermediate fractions returned duplicate images");
            const auto center=(height/2*width+width/2)*4;
            require(generated[i][0][center]>generated[i-1][0][center],"RIFE controlled fade temporal order reversed");
        }
    }
    xrfg::D3D12NvidiaGpuTiming timing{};
    require(synth.consume_nvidia_gpu_timing(&timing)==S_OK && timing.total_microseconds>0,"RIFE multi whole batch GPU timing");
    std::cout<<"RIFE_MULTI model="<<model<<" factor="<<factor<<" async="<<asynchronous<<" total_us="<<timing.total_microseconds<<" values=";
    for(const auto& image:generated)std::cout<<unsigned(image[0][(height/2*width+width/2)*4])<<',';
    std::cout<<std::endl;
    require_frame_start_gate(synth,"RIFE multi repeat gate");
    require_hresult(synth.submit_pair(cb,views,views,0,0,&pair,{}, {},false,1.F/factor,{},extra),"RIFE multi repeat");
    require_hresult(synth.wait_for_previous_submission(30000),"RIFE multi repeat done");
    for(unsigned i=0;i<factor-1;++i)require(readback_pattern(fixture,outputs[i],D3D12_RESOURCE_STATE_RENDER_TARGET)==pb,"RIFE repeated multi output invalid");
    require_hresult(synth.reconfigure(xrfg::D3D12OpticalFlowBackend::nvidia,options,xrfg::D3D12FrameGenerationMode::ofxr),"RIFE multi reconfigure");
    fixture.require_no_debug_errors();
}

#include "rife_vulkan_cold_tests.inc"

// A queued optical-flow wait in one projection resource must not prevent the
// sibling resource from packing/copying its already-ready source. Use deferred
// providers so this ownership test needs neither OFA nor a RIFE installation.
void test_independent_projection_queues(D3D12WarpFixture& fixture) {
    constexpr UINT width=256,height=128;
    std::array<ComPtr<ID3D12Resource>,2> input,real,synthetic;
    std::array<std::shared_ptr<xrfg::D3D12SwapchainHistory>,2> histories;
    std::array<xrfg::D3D12FrameSynthesizer,2> engines;
    std::array<xrfg::D3D12HistoryCaptureTicket,2> captures{};
    std::array<xrfg::D3D12FrameSynthesisTicket,2> tickets{};
    const auto pixels=translated_motion_pattern(width,height,{0,0});
    for(unsigned eye=0;eye<2;++eye) {
        input[eye]=create_source_texture(fixture,width,height);
        real[eye]=create_source_texture(fixture,width,height);
        synthetic[eye]=create_source_texture(fixture,width,height);
        upload_pattern(fixture,input[eye].Get(),pixels);
        std::array<ID3D12Resource*,1> inputs{input[eye].Get()},reals{real[eye].Get()},outputs{synthetic[eye].Get()};
        histories[eye]=std::make_shared<xrfg::D3D12SwapchainHistory>();
        require_hresult(histories[eye]->initialize(fixture.device(),fixture.queue(),inputs,D3D12_RESOURCE_STATE_RENDER_TARGET),"isolated history");
        require_hresult(engines[eye].initialize(fixture.device(),fixture.queue(),histories[eye],reals,outputs,kFormat,
            D3D12_RESOURCE_STATE_RENDER_TARGET,xrfg::D3D12OpticalFlowBackend::fidelity_fx,{},false,
            xrfg::D3D12FrameGenerationMode::ofxr,false,true,true),"isolated engine");
        require_hresult(histories[eye]->capture(0,&captures[eye]),"isolated capture");
        require_hresult(histories[eye]->commit(captures[eye]),"isolated commit");
    }
    // All input copies predate this gate; only the first engine is held.
    require_hresult(histories[1]->wait_for_idle(),"isolated sources ready");
    ComPtr<ID3D12Fence> gate;
    require_hresult(fixture.device()->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&gate)),"isolated gate");
    require_hresult(engines[0].submission_queue()->Wait(gate.Get(),1),"hold first projection");
    std::jthread rescue([gate]{std::this_thread::sleep_for(std::chrono::milliseconds(700));gate->Signal(1);});
    const auto views=make_reprojection_views();
    require_hresult(engines[0].submit_copy(captures[0],views,0,&tickets[0]),"held copy");
    require_hresult(engines[1].submit_copy(captures[1],views,0,&tickets[1]),"sibling copy");
    const auto sibling=engines[1].wait_for_previous_submission(250);
    const bool first_pending=engines[0].submission_fence(tickets[0])->GetCompletedValue()<tickets[0].fence_value;
    require_hresult(gate->Signal(1),"release isolated gate");rescue.join();
    for(auto& engine:engines)require_hresult(engine.wait_for_previous_submission(3000),"isolated drain");
    require_hresult(sibling,"sibling projection inherited first projection GPU wait");
    require(first_pending,"held projection was falsely reported complete");
    require(engines[0].submission_queue()!=engines[1].submission_queue(),"projection queues alias");
    for(unsigned eye=0;eye<2;++eye) {
        require(readback_pattern(fixture,real[eye].Get(),D3D12_RESOURCE_STATE_RENDER_TARGET)==pixels,"isolated pixels");
        require_hresult(engines[eye].resume_flow_resources(),"isolated lazy provider upgrade");
        require(engines[eye].submission_queue().Get()!=fixture.queue(),"lazy provider upgrade lost isolation");
        require_hresult(engines[eye].reconfigure(xrfg::D3D12OpticalFlowBackend::fidelity_fx,{}),"isolated method switch");
        require(engines[eye].submission_queue().Get()!=fixture.queue(),"method switch lost isolation");
    }
    fixture.require_no_debug_errors();
    std::cout<<"Independent projection queues: held peer, exact pixels, lazy upgrade and reconfigure PASS\n";
}

// This is a dependency/identity test on tiny real NVIDIA inputs, not a
// performance benchmark. With B's producer blocked, raw A must already be
// readable from first S, while second B is still unfinished.
void test_aer_first_stream(D3D12WarpFixture& fixture) {
    constexpr UINT width=256,height=128;
    for(bool swap:{false,true}) {
        auto a=create_single_slice_texture(fixture,width,height),b=create_single_slice_texture(fixture,width,height);
        const auto clear=[&](ID3D12Resource* texture,float value) {
            D3D12_DESCRIPTOR_HEAP_DESC desc{};desc.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;desc.NumDescriptors=1;
            ComPtr<ID3D12DescriptorHeap> heap;require_hresult(fixture.device()->CreateDescriptorHeap(&desc,IID_PPV_ARGS(&heap)),"stream clear heap");
            auto rtv=heap->GetCPUDescriptorHandleForHeapStart();fixture.device()->CreateRenderTargetView(texture,nullptr,rtv);
            fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list){const float c[]{value,0,0,1};list->ClearRenderTargetView(rtv,c,0,nullptr);});
        };
        clear(a.Get(),.2F);clear(b.Get(),.4F);
        const auto raw=readback_single_slice(fixture,a.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET);
        const auto run=[&](bool stream) {
            auto real=create_single_slice_texture(fixture,width,height),first=create_single_slice_texture(fixture,width,height);
            fixture.execute_and_wait([&](ID3D12GraphicsCommandList* list){for(auto* r:{real.Get(),first.Get()}){auto q=transition_barrier(r,D3D12_RESOURCE_STATE_RENDER_TARGET,D3D12_RESOURCE_STATE_COMMON);list->ResourceBarrier(1,&q);}});
            ID3D12Resource* inputs[]{a.Get(),b.Get()},*reals[]{real.Get()},*firsts[]{first.Get()};
            auto history=std::make_shared<xrfg::D3D12SwapchainHistory>();
            require_hresult(history->initialize(fixture.device(),fixture.queue(),inputs,D3D12_RESOURCE_STATE_RENDER_TARGET),"stream history");
            xrfg::D3D12NvidiaOpticalFlowOptions options;options.ofr=true;options.ofr_swap=swap;
            xrfg::D3D12FrameSynthesizer synth;
            require_hresult(synth.initialize(fixture.device(),fixture.queue(),history,reals,firsts,kFormat,D3D12_RESOURCE_STATE_COMMON,
                xrfg::D3D12OpticalFlowBackend::nvidia,options,false,xrfg::D3D12FrameGenerationMode::ofxr,false,false,true),"stream engine");
            auto view=make_reprojection_views()[swap?0:1];view.logical_eye=swap?0:1;view.array_slice=0;view.image_rect={0,0,width,height};
            xrfg::D3D12HistoryCaptureTicket ca{},cb{};xrfg::D3D12FrameSynthesisTicket ticket{};
            require_hresult(history->capture(0,&ca),"stream capture A");require_hresult(history->commit(ca),"stream commit A");
            require_hresult(synth.submit_prime(ca,{&view,1},0,&ticket),"stream prime");require_hresult(synth.wait_for_previous_submission(3000),"stream prime done");
            ComPtr<ID3D12Fence> gate;require_hresult(fixture.device()->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&gate)),"stream gate");
            if(stream)require_hresult(fixture.queue()->Wait(gate.Get(),1),"hold current source B");
            std::jthread rescue([gate,stream]{if(stream)std::this_thread::sleep_for(std::chrono::milliseconds(700));gate->Signal(1);});
            require_hresult(history->capture(1,&cb),"stream capture B");require_hresult(history->commit(cb),"stream commit B");
            require_hresult(synth.submit_pair(cb,{&view,1},{&view,1},0,0,&ticket,{}, {},false,.5F,{}, {},false,3,false,stream),"stream pair");
            bool early=false,pending=false;std::vector<std::uint8_t> before;
            HANDLE ready=CreateEventW(nullptr,FALSE,FALSE,nullptr);require(ready!=nullptr,"stream event");
            auto fence=synth.submission_fence(ticket);
            if(stream) {
                require_hresult(fence->SetEventOnCompletion(ticket.synthetic_fence_value,ready),"stream first receipt");
                early=WaitForSingleObject(ready,250)==WAIT_OBJECT_0;
                pending=fence->GetCompletedValue()<ticket.fence_value;
                if(early && pending) {
                    ComPtr<ID3D12CommandQueue> reader;D3D12_COMMAND_QUEUE_DESC desc{};desc.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;
                    require_hresult(fixture.device()->CreateCommandQueue(&desc,IID_PPV_ARGS(&reader)),"stream independent native reader");
                    before=readback_single_slice(fixture,first.Get(),D3D12_RESOURCE_STATE_COMMON,reader.Get());
                }
            }
            require_hresult(gate->Signal(1),"release stream input");rescue.join();
            require_hresult(synth.wait_for_previous_submission(3000),"stream full drain");CloseHandle(ready);
            if(stream) {
                require(ticket.aer_streamed && early && pending,"first AER output waited for the current newer eye");
                require(before==raw,"early AER source is not the exact previous same-eye image");
            }
            require(readback_single_slice(fixture,first.Get(),D3D12_RESOURCE_STATE_COMMON)==raw,"late generation overwrote the already-published first image");
            return readback_single_slice(fixture,real.Get(),D3D12_RESOURCE_STATE_COMMON);
        };
        const auto reference=run(false),streamed=run(true);
        require(reference==streamed,"streaming changed second AER pixels");
        std::cout<<"AER_FIRST_STREAM swap="<<swap<<" early/raw-first,blocked-second,independent read and exact legacy second PASS\n";
    }
    fixture.require_no_debug_errors();
}

// Reproduce a foreign eye's future-acquire wait on the session synthesis queue.
// Its acquire becomes ready only after this eye's output reaches the runtime.
// An async worker must not inherit that unrelated wait ahead of its own copy.
void test_rife_eye_queue(D3D12WarpFixture& fixture) {
    constexpr UINT width=256,height=128;
    std::array<ComPtr<ID3D12Resource>,2> input,real,synthetic;
    std::array<std::shared_ptr<xrfg::D3D12SwapchainHistory>,2> histories;
    std::array<xrfg::D3D12FrameSynthesizer,2> synths;
    std::array<xrfg::D3D12HistoryCaptureTicket,2> captures{};
    std::array<xrfg::D3D12FrameSynthesisTicket,2> tickets{};
    std::array<StereoPattern,2> expected{
        translated_motion_pattern(width,height,{0,0}),
        translated_motion_pattern(width,height,{6,6})};
    ComPtr<ID3D12CommandQueue> background;
    D3D12_COMMAND_QUEUE_DESC desc{};desc.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;
    require_hresult(fixture.device()->CreateCommandQueue(&desc,IID_PPV_ARGS(&background)),"eye shared queue");
    xrfg::D3D12NvidiaOpticalFlowOptions options{};
    options.rife_model=2;options.rife_async=true;
    options.input_scale=xrfg::D3D12NvidiaInputScale::quarter;
    for(unsigned eye=0;eye<2;++eye){
        input[eye]=create_source_texture(fixture,width,height);
        real[eye]=create_source_texture(fixture,width,height);
        synthetic[eye]=create_source_texture(fixture,width,height);
        upload_pattern(fixture,input[eye].Get(),expected[eye]);
        std::array<ID3D12Resource*,1> inputs{input[eye].Get()},reals{real[eye].Get()},outputs{synthetic[eye].Get()};
        histories[eye]=std::make_shared<xrfg::D3D12SwapchainHistory>();
        require_hresult(histories[eye]->initialize(fixture.device(),fixture.queue(),inputs,D3D12_RESOURCE_STATE_RENDER_TARGET),"eye history");
        require_hresult(synths[eye].initialize(fixture.device(),background.Get(),histories[eye],reals,outputs,kFormat,
            D3D12_RESOURCE_STATE_RENDER_TARGET,xrfg::D3D12OpticalFlowBackend::nvidia,options,true),"eye initialize");
        require_hresult(histories[eye]->capture(0,&captures[eye]),"eye capture");
        require_hresult(histories[eye]->commit(captures[eye]),"eye commit");
    }
    ComPtr<ID3D12Fence> future_acquire;
    require_hresult(fixture.device()->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&future_acquire)),"eye acquire gate");
    require_hresult(background->Wait(future_acquire.Get(),1),"foreign eye acquire wait");
    // This is a bounded negative control: rescue only our own test fence.
    // Even the old implementation must drain normally, without a hung GPU.
    std::jthread rescue([future_acquire]{
        std::this_thread::sleep_for(std::chrono::milliseconds(700));future_acquire->Signal(1);
    });
    const auto views=make_reprojection_views();
    require_hresult(synths[0].submit_prime(captures[0],views,0,&tickets[0]),"eye first prime");
    require_hresult(synths[0].synchronize_consumer_queue(fixture.queue(),tickets[0]),"eye first consumer join");
    require_hresult(fixture.queue()->Signal(future_acquire.Get(),1),"eye future acquire signal");
    require_hresult(synths[1].synchronize_producer_queue(fixture.queue()),"eye second producer join");
    require_hresult(synths[1].submit_prime(captures[1],views,0,&tickets[1]),"eye second prime");
    const auto first=synths[0].wait_for_previous_submission(250);
    const auto second=synths[1].wait_for_previous_submission(250);
    rescue.join();
    require_hresult(synths[0].wait_for_previous_submission(30000),"eye first drain");
    require_hresult(synths[1].wait_for_previous_submission(30000),"eye second drain");
    require_hresult(first,"RIFE first eye blocked behind foreign acquire");
    require_hresult(second,"RIFE second eye did not follow first eye completion");
    for(unsigned eye=0;eye<2;++eye)
        require(readback_pattern(fixture,real[eye].Get(),D3D12_RESOURCE_STATE_RENDER_TARGET)==expected[eye],"eye queue changed real pixels");
    // Switch while a private RIFE eye still owns submitted work. The new
    // method must drain it, then restore the original transport queue whose
    // interop reuse fences the session continues to signal.
    for(unsigned eye=0;eye<2;++eye) {
        const auto private_queue=synths[eye].submission_queue();
        require(private_queue.Get()!=background.Get(),"asynchronous RIFE must own a private queue");
        ComPtr<ID3D12Fence> switching;
        require_hresult(fixture.device()->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&switching)),"roundtrip gate");
        require_hresult(synths[eye].retire_previous(),"retire completed anchor before new roundtrip prime");
        require_hresult(histories[eye]->capture(0,&captures[eye]),"fresh roundtrip source capture");
        require_hresult(histories[eye]->commit(captures[eye]),"fresh roundtrip source commit");
        require_hresult(private_queue->Wait(switching.Get(),1),"hold pending RIFE prime");
        std::jthread rescue_switch([switching]{std::this_thread::sleep_for(std::chrono::milliseconds(700));switching->Signal(1);});
        require_hresult(synths[eye].submit_prime(captures[eye],views,0,&tickets[eye]),"pending RIFE switch prime");
        auto changing=std::async(std::launch::async,[&]{return synths[eye].reconfigure(xrfg::D3D12OpticalFlowBackend::fidelity_fx,{});});
        const auto blocked=changing.wait_for(std::chrono::milliseconds(40))==std::future_status::timeout;
        require_hresult(switching->Signal(1),"release roundtrip gate");
        require_hresult(changing.get(),"RIFE to optical roundtrip");
        require(blocked,"method switch destroyed resources before pending RIFE work retired");
        require(synths[eye].submission_queue().Get()==background.Get(),"leaving RIFE retained the private eye queue instead of session transport");
        require_hresult(synths[eye].reconfigure(xrfg::D3D12OpticalFlowBackend::nvidia,options),"optical to RIFE roundtrip");
        require(synths[eye].submission_queue().Get()!=background.Get(),"returning to RIFE reused transport as its eye queue");
        require_hresult(synths[eye].reconfigure(xrfg::D3D12OpticalFlowBackend::fidelity_fx,{}),"second RIFE to optical roundtrip");
        require(synths[eye].submission_queue().Get()==background.Get(),"repeated method switch lost original session transport");
    }
    fixture.require_no_debug_errors();
    std::cout<<"RIFE independent eye queues: startup copies and consumer joins PASS\n";
}

// Deliberately queue two frames while their producer is blocked. Their camera,
// images and completion receipts must remain independent after the API returns.
void test_rife_pipeline(D3D12WarpFixture& fixture,bool refusal=false) {
    constexpr UINT width=256,height=128;
    std::array<ComPtr<ID3D12Resource>,3> input,real,synthetic;
    std::array<ID3D12Resource*,3> inputs{},reals{},outputs{};
    auto first=translated_motion_pattern(width,height,{0,0}),last=first;
    for(auto& eye:last)for(std::size_t i=0;i<eye.size();++i)if(i%4!=3)eye[i]=255-eye[i];
    for(UINT i=0;i<3;++i){
        input[i]=create_source_texture(fixture,width,height);real[i]=create_source_texture(fixture,width,height);
        synthetic[i]=create_source_texture(fixture,width,height);
        inputs[i]=input[i].Get();reals[i]=real[i].Get();outputs[i]=synthetic[i].Get();
        upload_pattern(fixture,inputs[i],i==2?last:first);
    }
    ComPtr<ID3D12CommandQueue> background;D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;
    require_hresult(fixture.device()->CreateCommandQueue(&desc,IID_PPV_ARGS(&background)),"RIFE pipeline queue");
    auto history=std::make_shared<xrfg::D3D12SwapchainHistory>();
    require_hresult(history->initialize(fixture.device(),fixture.queue(),inputs,D3D12_RESOURCE_STATE_RENDER_TARGET),"RIFE pipeline history");
    xrfg::D3D12NvidiaOpticalFlowOptions options{};options.rife_model=2;options.rife_async=true;options.input_scale=xrfg::D3D12NvidiaInputScale::quarter;
    auto synth=std::make_unique<xrfg::D3D12FrameSynthesizer>();
    require_hresult(synth->initialize(fixture.device(),background.Get(),history,reals,outputs,kFormat,
        D3D12_RESOURCE_STATE_RENDER_TARGET,xrfg::D3D12OpticalFlowBackend::nvidia,options,true),"RIFE pipeline init");
    const auto views=make_reprojection_views();
    xrfg::D3D12HistoryCaptureTicket a{},b{},c{};
    xrfg::D3D12FrameSynthesisTicket prime{},one{},two{};
    require_hresult(history->capture(0,&a),"RIFE pipeline A");require_hresult(history->commit(a),"RIFE pipeline commit A");
    require_hresult(synth->submit_prime(a,views,0,&prime),"RIFE pipeline prime");
    require_hresult(synth->wait_for_previous_submission(30000),"RIFE pipeline prime done");
    ComPtr<ID3D12Fence> gate;
    require_hresult(fixture.device()->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&gate)),"RIFE pipeline gate");
    require_hresult(fixture.queue()->Wait(gate.Get(),1),"RIFE pipeline delay");
    // Always release the fixture even if a submission incorrectly waits inline.
    std::thread release([gate]{std::this_thread::sleep_for(std::chrono::milliseconds(500));gate->Signal(1);});
    const auto start=std::chrono::steady_clock::now();
    HRESULT result=history->capture(1,&b);if(SUCCEEDED(result))result=history->commit(b);
    if(SUCCEEDED(result))result=synth->submit_pair(b,views,views,0,1,&one,{}, {},false,refusal?.25F:.5F,{},refusal?std::optional<xrfg::D3D12ExtraSynthetic>{{1,.5F,views,2,.75F,views}}:std::nullopt);
    if(!refusal && SUCCEEDED(result)){
        result=history->capture(2,&c);if(SUCCEEDED(result))result=history->commit(c);
        if(SUCCEEDED(result))result=synth->submit_pair(c,views,views,1,2,&two);
    }
    const auto elapsed=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
    release.join();require_hresult(result,"RIFE queued immutable pairs");
    require(elapsed<300,"RIFE FIFO submissions waited inline");
    auto fence=synth->submission_fence(refusal?one:two);require(fence!=nullptr,"RIFE future GPU fence");
    if(!refusal)require(two.fence_value>one.fence_value,"RIFE completion order is monotonic");
    // The destructor must drain CPU jobs before submitting its GPU tail.
    synth.reset();
    require(fence->GetCompletedValue()>=(refusal?one.fence_value:two.fence_value),"RIFE destruction lost queued work");
    const auto first_real=readback_pattern(fixture,reals[1],D3D12_RESOURCE_STATE_RENDER_TARGET);
    const auto first_generated=readback_pattern(fixture,outputs[0],D3D12_RESOURCE_STATE_RENDER_TARGET);
    require(first_real==first,"RIFE queued real B changed");
    if(refusal){
        require(one.native_result && one.native_result->resolve()==0,"RIFE failed inference counted as generation");
        require(first_generated==first,"RIFE worker refusal did not provide valid fallback colour");
        require(one.native_result->outputs==3,"RIFE failed batch lost output count");
        for(unsigned i=1;i<3;++i)require(readback_pattern(fixture,outputs[i],D3D12_RESOURCE_STATE_RENDER_TARGET)==first,"RIFE failed batch left an output uninitialized");
    }else{
        require(one.native_result->resolve()==1 && two.native_result->resolve()==1,"RIFE queued content decisions crossed");
        require(readback_pattern(fixture,reals[2],D3D12_RESOURCE_STATE_RENDER_TARGET)==last,"RIFE next job replaced earlier real");
        require(first_generated!=readback_pattern(fixture,outputs[1],D3D12_RESOURCE_STATE_RENDER_TARGET),"RIFE queued temporal inputs crossed");
    }
    fixture.require_no_debug_errors();
    std::cout<<"RIFE "<<(refusal?"refusal fallback":"two-job FIFO and shutdown")<<" PASS submit_ms="<<elapsed<<std::endl;
}


#ifdef OFXR_TEST_DJULES_ROUTE
void test_djules_extra_output(D3D12WarpFixture& fixture) {
    constexpr UINT width=256,height=128;
    auto a=create_source_texture(fixture,width,height,DXGI_FORMAT_R8G8B8A8_UNORM);
    auto b=create_source_texture(fixture,width,height,DXGI_FORMAT_R8G8B8A8_UNORM);
    auto ca=create_source_texture(fixture,width,height,DXGI_FORMAT_R8G8B8A8_UNORM);
    auto cb=create_source_texture(fixture,width,height,DXGI_FORMAT_R8G8B8A8_UNORM);
    auto s1=create_source_texture(fixture,width,height,DXGI_FORMAT_R8G8B8A8_UNORM);
    auto s2=create_source_texture(fixture,width,height,DXGI_FORMAT_R8G8B8A8_UNORM);
    std::array<ID3D12Resource*,2> inputs{a.Get(),b.Get()}, real{ca.Get(),cb.Get()}, outputs{s1.Get(),s2.Get()};
    // Translate the same scene: a full-screen colour change is a cut and the
    // surviving FidelityFX cut detector correctly returns current on both outputs.
    const auto pa=translated_motion_pattern(width,height,{0,0});
    const auto pb=translated_motion_pattern(width,height,{6,6});
    const auto expected_first=translated_motion_pattern(width,height,{2,2});
    const auto expected_second=translated_motion_pattern(width,height,{4,4});
    upload_pattern(fixture,a.Get(),pa); upload_pattern(fixture,b.Get(),pb);
    auto history=std::make_shared<xrfg::D3D12SwapchainHistory>();
    require(operation_succeeded(history->initialize(fixture.device(),fixture.queue(),inputs,D3D12_RESOURCE_STATE_RENDER_TARGET)),"extra history");
    xrfg::D3D12FrameSynthesizer synth;
    require(operation_succeeded(synth.initialize(fixture.device(),fixture.queue(),history,real,outputs,
        DXGI_FORMAT_R8G8B8A8_UNORM,D3D12_RESOURCE_STATE_RENDER_TARGET)),"extra initialize");
    const auto views=make_reprojection_views();
    xrfg::D3D12HistoryCaptureTicket ta{},tb{}; xrfg::D3D12FrameSynthesisTicket prime{},pair{};
    require(operation_succeeded(history->capture(0,&ta))&&operation_succeeded(history->commit(ta))&&
        operation_succeeded(synth.submit_prime(ta,views,0,&prime)),"extra prime");
    require_frame_start_gate(synth,"extra prime fence");
    require(operation_succeeded(history->capture(1,&tb))&&operation_succeeded(history->commit(tb)),"extra capture");
    require(synth.submit_pair(tb,views,views,0,1,&pair,{}, {},false,1.0F/3.0F,{},
        xrfg::D3D12ExtraSynthetic{0,2.0F/3.0F})==E_INVALIDARG,"same destination accepted");
    ComPtr<ID3D12Fence> readiness_gate;
    require(operation_succeeded(fixture.device()->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&readiness_gate))),"ready gate");
    require(operation_succeeded(fixture.queue()->Wait(readiness_gate.Get(),1)),"ready queue gate");
    const HRESULT submitted=synth.submit_pair(tb,views,views,0,1,&pair,{}, {},false,1.0F/3.0F,{},
        xrfg::D3D12ExtraSynthetic{1,2.0F/3.0F});
    const HRESULT pending=SUCCEEDED(submitted)?synth.ticket_available(pair):submitted;
    readiness_gate->Signal(1); // release before every assertion/destructor
    require(operation_succeeded(submitted),"two-output pair");
    require(pending==S_FALSE,"unfinished owned ticket was reported ready");
    require_frame_start_gate(synth,"two-output fence");
    require(synth.ticket_available(pair)==S_OK,"completed owned ticket was not reported ready");
    require(synth.ticket_available({})==E_INVALIDARG,"empty readiness ticket accepted");
    const auto first=readback_pattern(fixture,s1.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET);
    const auto second=readback_pattern(fixture,s2.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET);
    require(readback_pattern(fixture,cb.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET)==pb,"3X real copy changed");
    for(UINT eye=0;eye<kEyeCount;++eye) {
        const auto a1=mean_absolute_rgb_error(first,expected_first,width,height,eye,16);
        const auto a2=mean_absolute_rgb_error(first,expected_second,width,height,eye,16);
        const auto b1=mean_absolute_rgb_error(second,expected_first,width,height,eye,16);
        const auto b2=mean_absolute_rgb_error(second,expected_second,width,height,eye,16);
        std::cout << "extra fractions eye=" << eye << " errors=" << a1 << ',' << a2 << ',' << b1 << ',' << b2 << '\n';
        require(a1<a2 && b2<b1,"two outputs lost independent fractions");
    }
    fixture.require_no_debug_errors();
    std::cout << "DJ extra GPU: two fractions, one pair fence, real identity, alias refusal\n";
}
#endif

#include "native_dlssg_gpu.inc"

#include "panel_synthesis_tests.inc"

}  // namespace

#include "r19_upstream_camera.inc"
#include "hybrid_gpu.inc"

#include "history_v474_wait_tests.inc"
#include "synthesis_memory_lifecycle_tests.inc"
#include "xrfg/d3d12_guide_ownership.hpp"
#include "guide_device_ownership.inc"
#include "aer_guide_endpoints.inc"
#include "rife_switch_lifecycle.inc"
#include "aer_unused_current_tests.inc"


class NgxHostDeviceProbe final:public ReportedDeviceAlias {
    ComPtr<ID3D12Device> native_;
public:
    unsigned heaps{};
    explicit NgxHostDeviceProbe(ID3D12Device* native):ReportedDeviceAlias(native,true,false,nullptr,xrfg::d3d_native::reshade_unwrapped_guid),native_(native){}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid,void** output) override {
        const auto result=ReportedDeviceAlias::QueryInterface(iid,output);
        return result==E_NOINTERFACE?native_->QueryInterface(iid,output):result;
    }
    HRESULT STDMETHODCALLTYPE CreateDescriptorHeap(const D3D12_DESCRIPTOR_HEAP_DESC* desc,REFIID iid,void** output) override {
        ++heaps;return native_->CreateDescriptorHeap(desc,iid,output);
    }
};
void test_native_private_context(bool hardware) {
    D3D12WarpFixture fixture(hardware);
    const auto before=xrfg::native_dlssg_lifetime_snapshot();
    if(!hardware) {
        require(xrfg::native_dlssg_max_generated_frames(fixture.device(),false)==0,"WARP must not advertise private DLSS-G");
        const auto after=xrfg::native_dlssg_lifetime_snapshot();
        require(after.shared_initializations==before.shared_initializations,"ordinary DLSS-G still initializes the game NGX context");
        auto source=create_source_texture(fixture);xrfg::D3D12NativeDlssG rejected;
        require(FAILED(rejected.initialize(fixture.device(),fixture.queue(),source->GetDesc(),kFormat)),"unsupported private provider must bypass");
        require(xrfg::native_dlssg_lifetime_snapshot().shared_initializations==before.shared_initializations,"failed private setup fell back to the unsafe game context");
        std::cout<<"Unsupported ordinary DLSS-G leaves shared NGX context untouched PASS\n";return;
    }
#ifdef XRFG_NATIVE_DLSSG
    ComPtr<NgxHostDeviceProbe> game;game.Attach(new NgxHostDeviceProbe(fixture.device()));
    const auto folder=std::filesystem::temp_directory_path()/L"ofxr-ngxc-context";std::filesystem::create_directories(folder);
    const auto dll=std::filesystem::absolute(L"nvngx_dlssg.dll").parent_path();const wchar_t* paths[]{dll.c_str()};
    NVSDK_NGX_FeatureCommonInfo info{};info.PathListInfo={paths,1};
    require(NVSDK_NGX_SUCCEED(NVSDK_NGX_D3D12_Init_with_ProjectID("2152e8d8-a3d7-4d4c-88a5-37f740f81036",NVSDK_NGX_ENGINE_TYPE_CUSTOM,"OFXR-Bridge",folder.c_str(),game.Get(),&info)),"seed game NGX with device proxy");
    const auto heap_count=game->heaps;
    test_native_dlss_packed_stereo(fixture,false);
    require(xrfg::native_dlssg_lifetime_snapshot().shared_initializations==before.shared_initializations,"native interpolation touched shared NGX init");
    require(game->heaps==heap_count,"private generation reused the game proxy heap allocator");
    NVSDK_NGX_Parameter* caps{};require(NVSDK_NGX_SUCCEED(NVSDK_NGX_D3D12_GetCapabilityParameters(&caps))&&caps,"game NGX context no longer alive");
    NVSDK_NGX_D3D12_DestroyParameters(caps);fixture.require_no_debug_errors();
    std::cout<<"Actual NVIDIA packed stereo interpolation with live proxy-initialized game NGX:private context,game allocator untouched PASS\n";
#endif
}

#include "independent_optical_ready_gpu.inc"
#include "independent_fidelity_overlap_gpu.inc"
#include "independent_streamed_optical_gpu.inc"

int main(int argc, char** argv) {
    if(argc>1 && std::string_view(argv[1])=="independent-streamed-optical") {
        try{D3D12WarpFixture fixture;test_independent_streamed_optical(fixture);return 0;}
        catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
    if(argc>1 && std::string_view(argv[1])=="independent-fidelity-overlap") {
        try{D3D12WarpFixture fixture;test_independent_fidelity_overlap(fixture);return 0;}
        catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
    if(argc>1 && std::string_view(argv[1])=="independent-optical-ready") {
        try{D3D12WarpFixture fixture;test_independent_optical_ready(fixture);return 0;}
        catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
    if(argc>1 && (std::string_view(argv[1])=="native-context-isolation" || std::string_view(argv[1])=="native-context-nvidia")) {
        try{test_native_private_context(std::string_view(argv[1])=="native-context-nvidia");return 0;}
        catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }

    if(argc>1 && std::string_view(argv[1])=="aer-unused-current") {
        try{test_aer_unused_current();return 0;}
        catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }

    if(argc>1 && std::string_view(argv[1])=="luke-token-owner") {
        try {
            D3D12WarpFixture fixture;
            test_protected_guide_snapshots(fixture);
            fixture.require_no_debug_errors();
            return 0;
        } catch(const std::exception& error) {std::cerr<<error.what()<<'\n';return 1;}
    }
    if(argc>1 && std::string_view(argv[1])=="luke-producer-probe") {
        try {
            D3D12WarpFixture fixture;
            class ProducerFactory final:public ReportedDeviceAlias {
                ID3D12Device* real_;
            public:
                unsigned calls{};
                explicit ProducerFactory(ID3D12Device* device,bool video=false):ReportedDeviceAlias(device,false,video),real_(device){}
                HRESULT STDMETHODCALLTYPE CreateCommandQueue(const D3D12_COMMAND_QUEUE_DESC* desc,REFIID iid,void** out) override {
                    ++calls;
                    ComPtr<ID3D12CommandQueue> real;
                    const auto hr=real_->CreateCommandQueue(desc,IID_PPV_ARGS(&real));
                    if(FAILED(hr))return hr;
                    ComPtr<ID3D12CommandQueue> wrapped;
                    wrapped.Attach(new QueueWithReportedDeviceAlias(real.Get(),this));
                    return wrapped->QueryInterface(iid,out);
                }
            };
            ComPtr<ProducerFactory> producer;producer.Attach(new ProducerFactory(fixture.device()));
            D3D12_COMMAND_QUEUE_DESC desc{};desc.Type=D3D12_COMMAND_LIST_TYPE_DIRECT;
            ComPtr<ID3D12CommandQueue> bridge;
            require_hresult(fixture.device()->CreateCommandQueue(&desc,IID_PPV_ARGS(&bridge)),"old bridge factory probe");
            const auto entry=[](ID3D12CommandQueue* queue){return (*reinterpret_cast<void***>(queue))[10];};
            require(producer->calls==0,"cached bridge factory must reproduce bypass of producer dispatch");
            ComPtr<ID3D12CommandQueue> probe;
            require_hresult(xrfg::probe_luke_producer_queue(producer.Get(),probe),"producer factory discovery");
            require(producer->calls==1 && entry(probe.Get())!=entry(bridge.Get()),
                "probe reused the bridge Execute implementation instead of the producer factory");
            ComPtr<ID3D12Device> hardware;
            require_hresult(D3D12CreateDevice(nullptr,D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&hardware)),"wrapped producer hardware");
            ComPtr<ProducerFactory> wrapped;wrapped.Attach(new ProducerFactory(hardware.Get(),true));
            ComPtr<ID3D12CommandQueue> allocation_probe,observed_probe,hardware_queue;
            require_hresult(hardware->CreateCommandQueue(&desc,IID_PPV_ARGS(&hardware_queue)),"allocation factory control");
            require_hresult(xrfg::probe_luke_producer_queue(wrapped.Get(),allocation_probe),"canonical allocation probe");
            require(wrapped->calls==0 && entry(allocation_probe.Get())==entry(hardware_queue.Get()),
                "allocation-only discovery must reproduce the missing wrapped producer entry");
            require_hresult(xrfg::probe_luke_producer_queue(wrapped.Get(),observed_probe,
                xrfg::LukeProducerQueueFactory::observed),"observed wrapper factory probe");
            require(wrapped->calls==1 && entry(observed_probe.Get())!=entry(allocation_probe.Get()),
                "wrapped producer Execute entry was lost behind its public video allocation owner");
            ComPtr<ID3D12Fence> observed_fence;
            require_hresult(hardware->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&observed_fence)),"observed probe real fence");
            require_hresult(observed_probe->Signal(observed_fence.Get(),1),"observed probe same backing GPU signal");
            HANDLE ready=CreateEventW(nullptr,FALSE,FALSE,nullptr);require(ready!=nullptr,"observed probe event");
            const auto signaled=observed_fence->SetEventOnCompletion(1,ready);
            const auto waited=SUCCEEDED(signaled)?WaitForSingleObject(ready,5000):WAIT_FAILED;CloseHandle(ready);
            require(waited==WAIT_OBJECT_0,"observed producer probe did not retain real backing");
            ComPtr<ID3D12CommandQueue> absent;
            require(FAILED(xrfg::probe_luke_producer_queue(nullptr,absent))&&!absent,"missing producer device admitted");
            test_public_video_allocation_owner(fixture);
            fixture.require_no_debug_errors();
            std::cout<<"Producer probe: allocation-only regression reproduced; both factory/Execute entries and real GPU fence, invalid-owner negatives PASS\n";
            return 0;
        } catch(const std::exception& error) {std::cerr<<error.what()<<'\n';return 1;}
    }
    if(argc>1 && std::string_view(argv[1])=="luke-owner-rebuild") {
        try {
            D3D12WarpFixture fixture(true);
            ComPtr<ReportedDeviceAlias> native;native.Attach(new ReportedDeviceAlias(fixture.device()));
            auto source=create_source_texture(fixture);
            const std::array<ID3D12Resource*,1> images{source.Get()};
            xrfg::D3D12SwapchainHistory rejected;
            xrfg::D3D12HistoryInitializationStage stage{};
            require(rejected.initialize(native.Get(),fixture.queue(),images,D3D12_RESOURCE_STATE_RENDER_TARGET,&stage)==E_INVALIDARG &&
                stage==xrfg::D3D12HistoryInitializationStage::arguments,"old split identity must reproduce the history refusal");
            for(unsigned round=0;round<3;++round) {
                ComPtr<ID3D12Device> owner;
                require_hresult(xrfg::luke_execution_owner(native.Get(),fixture.queue(),&owner),"select verified capture owner");
                require(owner.Get()==fixture.device(),"native discovery must retain the queue's allocation identity");
                xrfg::D3D12SwapchainHistory history;
                require_hresult(history.initialize(owner.Get(),fixture.queue(),images,D3D12_RESOURCE_STATE_RENDER_TARGET),"rebuild Luke history");
                xrfg::D3D12HistoryCaptureTicket capture{};
                require_hresult(history.capture(0,&capture),"capture after Luke history rebuild");
                require(capture.serial!=0,"re-enabled history must produce a capture ticket");
                require_hresult(history.wait_for_idle(),"retire rebuilt history");
            }
            ComPtr<UnprovedSameAdapterAlias> unrelated;unrelated.Attach(new UnprovedSameAdapterAlias(fixture.device()));
            ComPtr<ID3D12Device> refused;
            require(FAILED(xrfg::luke_execution_owner(unrelated.Get(),fixture.queue(),&refused)) && !refused,
                "same adapter without backing proof must remain refused");
            test_guide_device_ownership(fixture);
            std::cout<<"Luke execution owner: old refusal reproduced; three capture rebuilds and ownership negatives PASS\n";
            return 0;
        } catch(const std::exception& error) {std::cerr<<error.what()<<'\n';return 1;}
    }
    if(argc>1 && std::string_view(argv[1])=="aer-hybrid-capture") {
        try {
            D3D12WarpFixture fixture(true);
            auto& capture=xrfg::manager();capture.session=std::make_shared<xrfg::Session>();capture.active_frame=1;
            const auto session=capture.session;
            test_aer_split_eye_guide_endpoints(fixture,xrfg::D3D12FrameGenerationMode::ofxr,false,false,true);
            for(int eye:{0,1})for(const char* stage:{"hybrid_previous_eye","hybrid_current_eye","hybrid_generated_eye",
                    "hybrid_same_eye_motion","hybrid_guide_depth"}) {
                const auto found=std::find_if(session->shots.begin(),session->shots.end(),[&](const auto& shot){
                    return shot->info.eye==eye && std::string_view(shot->info.stage)==stage;});
                require(found!=session->shots.end(),std::string("missing actual Hybrid F8 image: ")+stage);
                const auto& shot=**found;require(SUCCEEDED(shot.status)&&shot.fence&&shot.fence_value&&
                    shot.fence->GetCompletedValue()>=shot.fence_value,"Hybrid readback lacks exact GPU completion");
                if(std::string_view(stage)=="hybrid_generated_eye") {
                    void* pixels{};D3D12_RANGE range{0,SIZE_T(shot.bytes)};
                    require_hresult(shot.readback->Map(0,&range,&pixels),"Hybrid output readback");
                    const auto red=static_cast<const unsigned char*>(pixels)[0];D3D12_RANGE empty{};shot.readback->Unmap(0,&empty);
                    require(eye?red>150:red<100,"Hybrid output readback mixed the physical eyes");
                }
            }
            capture.active_frame=0;capture.session.reset();fixture.require_no_debug_errors();
            std::cout<<"Hybrid F8: both eyes, actual generated pixels, exact input guides and submission fences PASS\n";return 0;
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
    if(argc>1 && (std::string_view(argv[1])=="aer-guide-alias" || std::string_view(argv[1])=="aer-guide-opaque")) {
        try {
            D3D12WarpFixture fixture(true);
            const bool opaque=std::string_view(argv[1])=="aer-guide-opaque";
            if(!opaque)test_guide_device_ownership(fixture);
            for(bool n1:{false,true}) {
                test_aer_split_eye_guide_endpoints(fixture,xrfg::D3D12FrameGenerationMode::fsr3,n1,true,false,opaque);
                test_aer_split_eye_guide_endpoints(fixture,xrfg::D3D12FrameGenerationMode::ofxr,n1,true,true,opaque);
            }
            fixture.require_no_debug_errors();return 0;
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
#ifdef XRFG_NATIVE_DLSSG
    if(argc>1 && (std::string_view(argv[1])=="aer-native-alias" || std::string_view(argv[1])=="aer-native-opaque")) {
        try {
            if(!native_test_has_supported_nvidia_adapter())return 77;
            D3D12WarpFixture fixture(true);
            require(xrfg::native_dlssg_lifetime_snapshot().shared_initializations==0,"alias test starts before shared NGX init");
            const bool opaque=std::string_view(argv[1])=="aer-native-opaque";
            for(bool n1:{false,true})test_aer_split_eye_guide_endpoints(fixture,xrfg::D3D12FrameGenerationMode::native_dlss,n1,true,false,opaque);
            require(xrfg::native_dlssg_lifetime_snapshot().shared_initializations==0,"alias entered shared NGX init");
            fixture.require_no_debug_errors();return 0;
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
    if(argc>1 && std::string_view(argv[1])=="owned-ngx-parameters") {
        try {
            xrfg::OwnedNgxParameters a,b;
            NVSDK_NGX_Parameter& table=a;
            unsigned u=19;int i{};float f{};double d{};unsigned long long wide{};void* ptr{};
            require(NVSDK_NGX_FAILED(table.Get("absent",&u)) && u==19,"missing private parameter must not invent a value");
            table.Set("width",3370u);require(NVSDK_NGX_SUCCEED(table.Get("width",&i)) && i==3370,"SDK integer query conversion");
            table.Set("width",3088);require(NVSDK_NGX_SUCCEED(table.Get("width",&u)) && u==3088,"SDK overwrite/cross-type integer");
            table.Set("fov",1.46F);require(NVSDK_NGX_SUCCEED(table.Get("fov",&d)) && std::abs(d-1.46)<.00001,"SDK float to double query");
            table.Set("near",.05);require(NVSDK_NGX_SUCCEED(table.Get("near",&f)) && std::abs(f-.05F)<.00001F,"SDK double to float query");
            table.Set("id",0xfedcba9876543210ULL);require(NVSDK_NGX_SUCCEED(table.Get("id",&wide)) && wide==0xfedcba9876543210ULL,"private64-bit identity must remain exact");
            require(NVSDK_NGX_FAILED(table.Get("id",&i)),"out-of-range integer query must not wrap");
            table.Set("invalid",std::numeric_limits<double>::quiet_NaN());require(NVSDK_NGX_FAILED(table.Get("invalid",&i)),"NaN cannot become a numeric integer");
            auto* resource=reinterpret_cast<ID3D12Resource*>(std::uintptr_t(0x12340000));
            table.Set("resource",resource);require(NVSDK_NGX_SUCCEED(table.Get("resource",&ptr)) && ptr==resource,"SDK resource/void pointer interoperability");
            ID3D12Resource* restored{};require(NVSDK_NGX_SUCCEED(table.Get("resource",&restored)) && restored==resource,"SDK typed resource query");
            table.Set("null",static_cast<ID3D11Resource*>(nullptr));require(NVSDK_NGX_SUCCEED(table.Get("null",&ptr)) && !ptr,"null SDK resource remains a present parameter");
            require(NVSDK_NGX_FAILED(table.Get("resource",&u)),"pointer cannot become a numeric parameter");
            require(NVSDK_NGX_FAILED(b.Get("width",&u)),"private feature maps cannot leak parameters into each other");
            table.Reset();require(NVSDK_NGX_FAILED(table.Get("width",&u)),"private reset clears only its own values");
            std::cout<<"Private NGX SDK parameter types, independent ownership and reset PASS\n";return 0;
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
    if(argc>1 && (std::string_view(argv[1])=="aer-native-isolated" ||
                 std::string_view(argv[1])=="aer-native-dynamic-clip")) {
        try {
            if(!native_test_has_supported_nvidia_adapter())return 77;
            D3D12WarpFixture fixture(true);
            require(xrfg::native_dlssg_lifetime_snapshot().shared_initializations==0,"isolated test must start before any shared NGX init");
            const auto frames=xrfg::native_dlssg_max_generated_frames(fixture.device(),true);
            require(frames>0 && frames<=xrfg::D3D12NativeFrameResult::kMaxOutputs,
                "private provider capability must retain supported outputs without exceeding transport capacity");
            const bool dynamic=std::string_view(argv[1])=="aer-native-dynamic-clip";
            for(bool n1:{false,true})test_aer_split_eye_guide_endpoints(fixture,xrfg::D3D12FrameGenerationMode::native_dlss,n1,false,false,false,dynamic);
            require(xrfg::native_dlssg_lifetime_snapshot().shared_initializations==0,"Luke capability/create/evaluate entered shared NGX initialization");
            fixture.require_no_debug_errors();
            std::cout<<"Actual private DLSS-G N1/N2 per-eye generation with zero shared NGX initialization PASS\n";return 0;
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
#endif
    if(argc>1&&std::string_view(argv[1])=="rife-switch-lifecycle") {
        try {D3D12WarpFixture fixture(true);test_rife_switch_lifecycle(fixture);fixture.require_no_debug_errors();return 0;}
        catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
    if(argc>1&&std::string_view(argv[1])=="aer-guide-occlusion") {
        try {D3D12WarpFixture fixture(true);test_guide_composer(fixture);test_guide_composer_occlusion(fixture);
            fixture.require_no_debug_errors();return 0;}
        catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
    if(argc>1&&std::string_view(argv[1])=="aer-native-compose") {
        try {D3D12WarpFixture fixture;test_guide_composer(fixture);fixture.require_no_debug_errors();return 0;}
        catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
    if (argc > 1 && std::string_view(argv[1]) == "uevr-osr-inflight") {
        try {
            D3D12WarpFixture fixture;
            test_uevr_osr_inflight(fixture);
            fixture.require_no_debug_errors();
            return 0;
        } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
    }
    if(argc>1&&(std::string_view(argv[1])=="uevr-aer-crop-hybrid" ||
        std::string_view(argv[1])=="uevr-aer-crop-fsr")) {
        try {
            D3D12WarpFixture fixture(true);
            const bool hybrid=std::string_view(argv[1])=="uevr-aer-crop-hybrid";
            for(bool n1:{false,true})test_aer_split_eye_guide_endpoints(fixture,hybrid?
                xrfg::D3D12FrameGenerationMode::ofxr:xrfg::D3D12FrameGenerationMode::fsr3,
                n1,false,hybrid,false,false,true);
            fixture.require_no_debug_errors();return 0;
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
    if(argc>1&&std::string_view(argv[1])=="aer-guide-fsr") {
        try {
            D3D12WarpFixture fixture(true);
            for(bool n1:{false,true})test_aer_split_eye_guide_endpoints(fixture,xrfg::D3D12FrameGenerationMode::fsr3,n1);
            fixture.require_no_debug_errors();return 0;
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
#ifdef XRFG_NATIVE_DLSSG
    if(argc>1&&std::string_view(argv[1])=="uevr-aer-crop-native") {
        try {
            if(!native_test_has_supported_nvidia_adapter())return 77;
            D3D12WarpFixture fixture(true);
            if(!xrfg::native_dlssg_max_generated_frames(fixture.device()))return 77;
            for(bool n1:{false,true})test_aer_split_eye_guide_endpoints(fixture,
                xrfg::D3D12FrameGenerationMode::native_dlss,n1,false,false,false,false,true);
            fixture.require_no_debug_errors();return 0;
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
    if(argc>1&&std::string_view(argv[1])=="aer-guide-native") {
        try {
            if(!native_test_has_supported_nvidia_adapter())return 77;
            D3D12WarpFixture fixture(true);
            if(!xrfg::native_dlssg_max_generated_frames(fixture.device()))return 77;
            for(bool n1:{false,true})test_aer_split_eye_guide_endpoints(fixture,xrfg::D3D12FrameGenerationMode::native_dlss,n1);
            fixture.require_no_debug_errors();return 0;
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
#endif
    if(argc>1&&std::string_view(argv[1])=="ofr-rife") {
        try {
            D3D12WarpFixture fixture(true);
            for(bool asynchronous:{false,true}) {
                StereoPattern reference{};xrfg::D3D12NvidiaOpticalFlowOptions options{};
                options.rife_model=2;options.rife_resolution_percent=18;options.rife_async=asynchronous;
                const auto backend=xrfg::D3D12OpticalFlowBackend::nvidia;
                test_stereo_motion_synthesis_beats_same_pixel_blend(fixture,backend,false,options,&reference);
                options.ofr=true;
                for(bool swap:{false,true}) {options.ofr_swap=swap;
                    for(unsigned mask:{3u,1u,2u})test_stereo_motion_synthesis_beats_same_pixel_blend(fixture,backend,mask==1,options,&reference,mask);
                }
            }
            fixture.require_no_debug_errors();return 0;
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
    if(argc>1&&std::string_view(argv[1])=="ofr") {
        try {
            D3D12WarpFixture fixture(true);
            for(auto backend:{xrfg::D3D12OpticalFlowBackend::fidelity_fx,xrfg::D3D12OpticalFlowBackend::nvidia}) {
                StereoPattern reference{};
                xrfg::D3D12NvidiaOpticalFlowOptions options{};
                test_stereo_motion_synthesis_beats_same_pixel_blend(fixture,backend,false,options,&reference);
                options.ofr=true;
                for(bool swap:{false,true}) {
                    options.ofr_swap=swap;
                    for(unsigned mask:{3u,1u,2u})test_stereo_motion_synthesis_beats_same_pixel_blend(fixture,backend,mask==1,options,&reference,mask);
                }
            }
            fixture.require_no_debug_errors();return 0;
        }catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }

    if(argc>1&&std::string_view(argv[1])=="panel") {
        try {
            D3D12WarpFixture fixture(true);
            test_flat_panel_marker_synthesis(fixture,xrfg::D3D12OpticalFlowBackend::fidelity_fx,false,true);
            for(UINT move:{6U,10U})test_flat_panel_marker_synthesis(fixture,xrfg::D3D12OpticalFlowBackend::fidelity_fx,false,true,move,true);
            fixture.require_no_debug_errors();return 0;
        } catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    }
    const bool trace_test = std::getenv("XRFG_TEST_GPU_TRACE") != nullptr;
    const auto trace_dir = std::filesystem::temp_directory_path() /
        ("xrfg-v072-gpu-" + std::to_string(GetCurrentProcessId()));
    if (trace_test) {
        std::filesystem::create_directories(trace_dir);
        std::ofstream(trace_dir / "ofxr_bridge.ini") <<
            "[diagnostics]\nlogging_enabled=1\nmax_file_mb=32\nflush_each_event=0\n";
        xrfg::bridge_flight_logger().initialize(trace_dir);
    }
    try {
        if(argc>1 && std::string_view(argv[1])=="fsr-continuity") {
            D3D12WarpFixture fixture(true);
            test_fsr_temporal_continuity(fixture);
            fixture.require_no_debug_errors(); return 0;
        }
        if(argc>1 && std::string_view(argv[1])=="rife-vulkan-load-cancel") {
            D3D12WarpFixture fixture(true);
            test_rife_vulkan_cold(fixture,true,4,384,false,true);
            fixture.require_no_debug_errors();return 0;
        }
        if(argc>1 && std::string_view(argv[1])=="rife-vulkan-mixed") {
            D3D12WarpFixture fixture(true);
            test_rife_stereo(fixture,3,608,544,xrfg::D3D12NvidiaInputScale::full,false,true);
            fixture.require_no_debug_errors();return 0;
        }
        if(argc>1 && std::string_view(argv[1])=="rife-vulkan-cold") {
            D3D12WarpFixture fixture(true);
            test_rife_vulkan_cold(fixture,true,4,384,true);
            test_rife_vulkan_cold(fixture,false,2,256,true);
            test_rife_vulkan_cold(fixture,true,3,384,false);
            test_rife_vulkan_cold(fixture,true,4,512,true,true);
            test_rife_vulkan_cold(fixture,true,4,512,true);
            fixture.require_no_debug_errors();return 0;
        }
        if(argc>1 && std::string_view(argv[1])=="rife-vulkan") {
            D3D12WarpFixture fixture(true);
            test_rife_stereo(fixture,3,256,128);
            test_rife_stereo(fixture,3,256,128,xrfg::D3D12NvidiaInputScale::fifth,false,true);
            for(unsigned factor:{3U,4U})test_rife_multiframe(fixture,3,factor,true);
            fixture.require_no_debug_errors();return 0;
        }
        if(argc>1 && std::string_view(argv[1])=="rife-headset") {
            D3D12WarpFixture fixture(true);
            for(int model:{2,3,4})for(auto scale:{xrfg::D3D12NvidiaInputScale::quarter,xrfg::D3D12NvidiaInputScale::fifth})
                test_rife_stereo(fixture,model,3700,3400,scale,true);
            fixture.require_no_debug_errors();return 0;
        }
        if(argc>1 && std::string_view(argv[1])=="rife-multi-headset") {
            D3D12WarpFixture fixture(true);for(unsigned factor:{3U,4U})test_rife_multiframe(fixture,3,factor,true,3700,3400);return 0;
        }
        if(argc>1 && std::string_view(argv[1])=="rife-multi") {
            D3D12WarpFixture fixture(true);
            for(int model:{2,3,4})for(unsigned factor:{3U,4U})for(bool async:{false,true})test_rife_multiframe(fixture,model,factor,async);
            test_rife_multiframe(fixture,3,4,true,512,256,xrfg::D3D12NvidiaInputScale::third);
            return 0;
        }
        if(argc>1 && std::string_view(argv[1])=="rife-refusal") {
            D3D12WarpFixture fixture(true);test_rife_pipeline(fixture,true);return 0;
        }
        if(argc>1 && std::string_view(argv[1])=="rife-eye-queue") {
            D3D12WarpFixture fixture(true);test_rife_eye_queue(fixture);return 0;
        }
        if(argc>1 && std::string_view(argv[1])=="rife-memory") {
            D3D12WarpFixture fixture(true);
            xrfg::D3D12Rife retained;
            require_hresult(retained.initialize(fixture.device(),fixture.queue(),kFormat,3,.18F),"idle worker initialize");
            const auto sample=[&](std::uint64_t after) {
                const auto deadline=GetTickCount64()+4000;
                xrfg::RifeMemoryStatus value;
                do {
                    const auto before=GetTickCount64();
                    value=xrfg::rife_memory_for_adapter(fixture.device()->GetAdapterLuid(),true);
                    require(GetTickCount64()-before<100,"cached VRAM request blocked on worker IPC");
                    if(value.active && value.valid && value.updated_ms>after)return value;
                    Sleep(10);
                }while(GetTickCount64()<deadline);
                throw std::runtime_error("idle worker never returned a fresh VRAM receipt");
            };
            const auto empty=sample(0);
            require(empty.process_id && !empty.private_bytes && !empty.reserved_bytes,"worker before CUDA must report measured zero private GPU bytes");
            test_rife_stereo(fixture,3,256,128,xrfg::D3D12NvidiaInputScale::fifth,false,true);
            const auto used=sample(empty.updated_ms);
            require(used.private_bytes>=used.reserved_bytes && used.private_bytes>0,"idle worker retained GPU allocation must remain counted");
            Sleep(5200); // exceed the old inference-only receipt lifetime
            const auto idle=sample(used.updated_ms+5000);
            require(idle.private_bytes>0,"idle VRAM must refresh without another inference");
            fixture.require_no_debug_errors();
            std::cout<<"RIFE VRAM before CUDA="<<empty.private_bytes<<" after inference="<<used.private_bytes<<" idle="<<idle.private_bytes<<" PASS\n";
            return 0;
        }
        if(argc>1 && std::string_view(argv[1])=="rife-async") {
            D3D12WarpFixture fixture(true);
            for(int model:{2,3,4})test_rife_stereo(fixture,model,256,128,xrfg::D3D12NvidiaInputScale::fifth,false,true);
            test_rife_pipeline(fixture);
            return 0;
        }
        if(argc>1 && std::string_view(argv[1])=="rife") {
            D3D12WarpFixture fixture(true);
            for(int model:{2,3,4})test_rife_stereo(fixture,model);
            fixture.require_no_debug_errors();return 0;
        }
        if(argc>1 && std::string_view(argv[1])=="optical-reprime-memory") {
            D3D12WarpFixture fixture;test_optical_reprime_memory(fixture);return 0;
        }
        if(argc>1 && std::string_view(argv[1])=="adaptive-history") {
            D3D12WarpFixture fixture;
            test_adaptive_history_memory(fixture);
            return 0;
        }
        if(argc>1 && std::string_view(argv[1])=="memory-lifecycle") {
            D3D12WarpFixture fixture;
            std::cout<<"MEMORY_TEST history begin"<<std::endl;
            test_history_memory_lifecycle(fixture);
            std::cout<<"MEMORY_TEST method begin"<<std::endl;
            test_synthesis_method_memory(fixture);
            fixture.require_no_debug_errors();
            return 0;
        }
        if(argc>1 && std::string_view(argv[1])=="init-diagnostics") {
            const auto root=std::filesystem::temp_directory_path()/("ofxr-init-guard-"+std::to_string(GetCurrentProcessId()));
            std::filesystem::create_directories(root);
            SetEnvironmentVariableW(L"OFXR_BRIDGE_PROFILE_DIR",root.c_str());
            std::ofstream(root/"ofxr_bridge.ini")<<"[diagnostics]\nlogging_enabled=1\n";
            auto& log=xrfg::bridge_flight_logger();log.initialize(root);
            require(log.enabled(),"initialization trace enabled only for isolated diagnostic fixture");
            D3D12WarpFixture fixture;
            auto color=create_source_texture(fixture);
            ID3D12Resource* sources[]{color.Get()};
            auto history=std::make_shared<xrfg::D3D12SwapchainHistory>();
            require_hresult(history->initialize(fixture.device(),fixture.queue(),sources,D3D12_RESOURCE_STATE_RENDER_TARGET),"diagnostic history");
            std::array<ComPtr<ID3D12Resource>,5> resources;
            for(auto& resource:resources)resource=create_source_texture(fixture);
            ID3D12Resource* current[]{resources[0].Get(),resources[1].Get(),resources[2].Get()};
            ID3D12Resource* synthetic[]{resources[3].Get(),resources[4].Get()};
            const auto initialize=[&](auto device,auto cur,auto syn,DXGI_FORMAT format=kFormat) {
                xrfg::D3D12FrameSynthesizer engine;
                return engine.initialize(device,fixture.queue(),history,cur,syn,format,
                    D3D12_RESOURCE_STATE_RENDER_TARGET,xrfg::D3D12OpticalFlowBackend::fidelity_fx,{},false,
                    xrfg::D3D12FrameGenerationMode::ofxr,false,true);
            };
            const auto cur=std::span<ID3D12Resource* const>(current);
            const auto syn=std::span<ID3D12Resource* const>(synthetic);
            require_hresult(initialize(fixture.device(),cur,syn),"independent three-current/two-synthetic destinations are valid");
            require(initialize(static_cast<ID3D12Device*>(nullptr),cur,syn)==E_INVALIDARG,"argument guard remains strict");
            current[0]=nullptr;
            require(initialize(fixture.device(),cur,syn)==E_INVALIDARG,"first resource guard remains strict");
            current[0]=resources[0].Get();
            require(initialize(fixture.device(),cur,syn,DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)==E_INVALIDARG,"incompatible typed view remains rejected");
            current[1]=current[0];
            require(initialize(fixture.device(),cur,syn)==E_INVALIDARG,"duplicate current resource remains rejected");
            current[1]=resources[1].Get();synthetic[1]=current[0];
            require(initialize(fixture.device(),cur,syn)==E_INVALIDARG,"overlapping synthetic resource remains rejected");
            log.flush();std::ifstream file(log.log_path());std::string text{std::istreambuf_iterator<char>(file),{}};
            for(unsigned stage=1;stage<=5;++stage)require(text.find("a="+std::to_string(0x661D0000ULL|stage)+" ")!=std::string::npos,
                "each rejected initialization contract has a distinct recorded stage");
            file.close();log.shutdown();
            synthetic[1]=resources[4].Get();
            require(initialize(static_cast<ID3D12Device*>(nullptr),cur,syn)==E_INVALIDARG,"disabled logger does not change rejection");
            fixture.require_no_debug_errors();
            std::cout<<"Initialization-only F9 guards: arguments, first texture, view format, current/synthetic uniqueness; valid3/2 destinations PASS\n";
            return 0;
        }
        if(argc>1 && std::string_view(argv[1])=="v474-wait") {
            D3D12WarpFixture fixture;test_v474_bounded_history_wait(fixture);return 0;
        }
        if (argc > 1 && std::string_view(argv[1]) == "array-stereo-guides") {
            D3D12WarpFixture fixture;
            test_array_stereo_guide_pairing(fixture);
            fixture.require_no_debug_errors();
            return 0;
        }
        if (argc>1 && std::string_view(argv[1])=="stellar-guides") {
            D3D12WarpFixture guides_fixture;
            test_dlss_motion_vector_stereo_stream_pairing(guides_fixture);
            test_dlss_motion_vector_per_eye_swapchains(guides_fixture);
            test_release_bound_dlss_guides(guides_fixture);
            test_hybrid_eye_identity_from_order(guides_fixture);
            test_guide_composer(guides_fixture);
            guides_fixture.require_no_debug_errors();
            std::cout << "Stellar R22 resolver/composer GPU checks passed\n";
            return 0;
        }
        if (argc>1 && std::string_view(argv[1])=="hybrid-depth-slices") {
            D3D12WarpFixture hybrid_fixture(true);
            test_hybrid_depth_slices(hybrid_fixture);
            hybrid_fixture.require_no_debug_errors();
            return 0;
        }
        if (argc>1 && std::string_view(argv[1])=="pso-gating") {
            D3D12WarpFixture pso_fixture(true);
            test_pso_gating_and_lazy_cursor_fix(pso_fixture);
            pso_fixture.require_no_debug_errors();
            return 0;
        }
        if (argc>1 && std::string_view(argv[1])=="hybrid") {
            D3D12WarpFixture hybrid_fixture(true);
            for(const auto scene : {HybridVectorScene::occlusion,HybridVectorScene::overlay,HybridVectorScene::fade}) {
                test_hybrid_motion_vector_occlusion_edges(hybrid_fixture,scene,false);
                test_hybrid_motion_vector_occlusion_edges(hybrid_fixture,scene,true);
                test_hybrid_motion_vector_occlusion_edges(hybrid_fixture,scene,true,true);
                for(const auto flow : {HybridFlow::nvidia_legacy,HybridFlow::nvidia_new}) {
                    test_hybrid_motion_vector_occlusion_edges(hybrid_fixture,scene,true,false,flow);
                    test_hybrid_motion_vector_occlusion_edges(hybrid_fixture,scene,true,true,flow);
                }
            }
            // 0.2 V505/V555: Hybrid's depth search keeps thin near bars.
            const double bars_without_depth = test_hybrid_bars(hybrid_fixture, false);
            require(bars_without_depth < 0.95, "hybrid bars without depth are whole: depth is not needed");
            xrfg::set_hybrid_depth_search(true);
            for (const auto backend : {xrfg::D3D12OpticalFlowBackend::fidelity_fx,
                                       xrfg::D3D12OpticalFlowBackend::nvidia}) {
                require(test_hybrid_bars(hybrid_fixture, true, backend) >= 0.95,
                    "hybrid bars with the depth search are not whole in the generated frame");
                for (const bool vertical : {false, true})
                    require(test_hybrid_bars(hybrid_fixture, true, backend, 512, vertical) >= 0.95,
                        "hybrid bars by the depth splat are not whole along either axis");
                for (const UINT outputs : {2U, 3U})
                    require(test_hybrid_bars(hybrid_fixture, true, backend, 256, false, outputs) >= 0.95,
                        "hybrid bars by the depth splat are not whole in every 3X/4X output");
                const double low_res = test_hybrid_bars(hybrid_fixture, true, backend, 256, false, 1, 2);
                std::cout << "hybrid bars, depth at 2/3 of the vectors: " << low_res << '\n';
                require(low_res >= 0.9, "depth at a resolution of its own did not reach the search");
                require(test_hybrid_bars(hybrid_fixture, true, backend, 256, false, 1, 3, true) >= 0.95,
                    "hybrid bars by forward depth are not whole");
                require(test_hybrid_bars(hybrid_fixture, true, backend, 256, false, 1, 5) >= 0.95,
                    "depth larger than the vectors did not reach the search");
            }
            SetEnvironmentVariableW(L"XRFG_DISABLE_DEPTH_SPLAT", L"1");
            require(test_hybrid_bars(hybrid_fixture, true) <= bars_without_depth + 0.05,
                "with the splat disabled the bars should be as without depth");
            SetEnvironmentVariableW(L"XRFG_DISABLE_DEPTH_SPLAT", nullptr);
            xrfg::set_hybrid_depth_search(false);
            require(test_hybrid_bars(hybrid_fixture, true) <= bars_without_depth + 0.05,
                "Depth search off did not reach the shader");
            hybrid_fixture.require_no_debug_errors();return 0;
        }
        if (argc>1 && std::string_view(argv[1])=="hybrid-hud") {
            // 0.2 V559-V573: Hybrid's HUD fix.
            D3D12WarpFixture hud_fixture(true);
            for (const auto backend : {xrfg::D3D12OpticalFlowBackend::fidelity_fx,
                                       xrfg::D3D12OpticalFlowBackend::nvidia}) {
                for (const auto scene : {HudScene::strokes, HudScene::pulsing, HudScene::panel,
                                         HudScene::panel_fast, HudScene::dark, HudScene::dim,
                                         HudScene::cockpit, HudScene::helmet_turn}) {
                    xrfg::set_hybrid_hud_fix(false);
                    const HudError off = test_hybrid_hud(hud_fixture, scene, backend);
                    xrfg::set_hybrid_hud_fix(true);
                    const HudError on = test_hybrid_hud(hud_fixture, scene, backend);
                    require(on.to_true < on.to_other, "the HUD fix left the HUD closer to its dragged place");
                    require(on.to_true <= off.to_true + 0.05, "the HUD fix made the HUD worse");
                }
                for (const auto scene : {HudScene::cockpit, HudScene::helmet_turn}) {
                    xrfg::set_hybrid_hud_fix(false);
                    const HudError off = test_hybrid_hud(hud_fixture, scene, backend, true);
                    xrfg::set_hybrid_hud_fix(true);
                    const HudError on = test_hybrid_hud(hud_fixture, scene, backend, true);
                    require(on.to_true < on.to_other, "in a synthetic camera the HUD left its place");
                    require(on.to_true <= off.to_true + 0.05, "in a synthetic camera the HUD fix made the HUD worse");
                }
                for (const UINT outputs : {2U, 3U}) {
                    const HudError on = test_hybrid_hud(hud_fixture, HudScene::dim, backend, false, outputs);
                    require(on.to_true < on.to_other, "a 3X/4X output's HUD was not held");
                }
                // Both eyes on one slice share the mask.
                xrfg::set_hybrid_hud_fix(false);
                const HudError wide_off = test_hybrid_hud_double_wide(hud_fixture, backend);
                xrfg::set_hybrid_hud_fix(true);
                const HudError wide_on = test_hybrid_hud_double_wide(hud_fixture, backend);
                require(wide_on.to_true < 1.0 && wide_on.to_true < wide_off.to_true,
                    "a double-wide image's HUD was not held in both eyes");
                // Without a mask the per-pixel stroke test stands in, and
                // holds the pixels before an edge: closer, not whole.
                xrfg::set_hybrid_hud_fix(false);
                const HudError unheld = test_hybrid_hud(hud_fixture, HudScene::pulsing, backend);
                xrfg::set_hybrid_hud_fix(true);
                SetEnvironmentVariableW(L"XRFG_DISABLE_STILL_MASK", L"1");
                const HudError plain = test_hybrid_hud(hud_fixture, HudScene::pulsing, backend);
                SetEnvironmentVariableW(L"XRFG_DISABLE_STILL_MASK", nullptr);
                require(plain.to_true < unheld.to_true, "the per-pixel stroke test did not reach the frame");
            }
            test_eye_order_measurement_on_gpu(hud_fixture, true);
            xrfg::set_hybrid_hud_fix(false);
            hud_fixture.require_no_debug_errors();return 0;
        }
        if (argc>1 && std::string_view(argv[1])=="hybrid-hud-sc") {
            D3D12WarpFixture sc_fixture(true);
            const std::array<std::pair<ScHudScenario, const char*>, 7> scenarios{{
                {ScHudScenario::textured_thin_bloom, "textured_thin_bloom_4x"},
                {ScHudScenario::fast_turn_96px, "fast_turn_96px_4x"},
                {ScHudScenario::dense_ladder, "dense_ladder_4x"},
                {ScHudScenario::contrast_sweep, "contrast_sweep_4x"},
                {ScHudScenario::thin_1px_diag_jitter, "thin_1px_diag_jitter_4x"},
                {ScHudScenario::head_turn_cockpit, "head_turn_cockpit_4x"},
                {ScHudScenario::textured_no_hud, "textured_no_hud_4x"},
            }};
            const bool bench_only = argc > 2 &&
                (std::string_view(argv[2]) == "bench" || std::string_view(argv[2]) == "profile");
            const bool profile_split = argc > 2 && std::string_view(argv[2]) == "profile";
            if (!bench_only) {
                for (const auto backend : {xrfg::D3D12OpticalFlowBackend::fidelity_fx,
                                           xrfg::D3D12OpticalFlowBackend::nvidia}) {
                    const char* bname = backend == xrfg::D3D12OpticalFlowBackend::nvidia ? "nvidia" : "ffx";
                    for (const auto& [sc, name] : scenarios) {
                        xrfg::set_hybrid_hud_fix(false);
                        const auto off = test_star_citizen_hud_scenario(sc_fixture, sc, backend, false, 3);
                        xrfg::set_hybrid_hud_fix(true);
                        const auto on = test_star_citizen_hud_scenario(sc_fixture, sc, backend, false, 3);
                        std::cout << "SC [" << bname << "] " << name
                                  << " | OFF hud=" << off.hud_mae << " halo=" << off.halo_mae
                                  << " wake=" << off.wake_mae << " ghost=" << off.ghost_px << " max=" << off.max_wake_err
                                  << " | ON hud=" << on.hud_mae << " halo=" << on.halo_mae
                                  << " wake=" << on.wake_mae << " ghost=" << on.ghost_px << " max=" << on.max_wake_err << '\n';
                    }
                    // Also check synthetic camera on head+stick turn cockpit.
                    xrfg::set_hybrid_hud_fix(false);
                    const auto off_sc = test_star_citizen_hud_scenario(
                        sc_fixture, ScHudScenario::head_turn_cockpit, backend, true, 3);
                    xrfg::set_hybrid_hud_fix(true);
                    const auto on_sc = test_star_citizen_hud_scenario(
                        sc_fixture, ScHudScenario::head_turn_cockpit, backend, true, 3);
                    std::cout << "SC [" << bname << "] head_turn_cockpit_syncam_4x"
                              << " | OFF hud=" << off_sc.hud_mae << " halo=" << off_sc.halo_mae
                              << " wake=" << off_sc.wake_mae << " ghost=" << off_sc.ghost_px << " max=" << off_sc.max_wake_err
                              << " | ON hud=" << on_sc.hud_mae << " halo=" << on_sc.halo_mae
                              << " wake=" << on_sc.wake_mae << " ghost=" << on_sc.ghost_px << " max=" << on_sc.max_wake_err << '\n';
                }
            }
            for (const auto backend : {xrfg::D3D12OpticalFlowBackend::fidelity_fx,
                                       xrfg::D3D12OpticalFlowBackend::nvidia}) {
                const auto d4_hud = bench_star_citizen_hud_gpu(sc_fixture, backend, true, 3);
                const auto d4_no = bench_star_citizen_hud_gpu(sc_fixture, backend, false, 3);
                if (profile_split) {
                    const auto d2_hud = bench_star_citizen_hud_gpu(sc_fixture, backend, true, 1);
                    const auto d2_no = bench_star_citizen_hud_gpu(sc_fixture, backend, false, 1);
                    const auto synth_hud = (d4_hud - d2_hud) / 2;
                    const auto mask_hud = d2_hud - synth_hud;
                    const auto synth_no = (d4_no - d2_no) / 2;
                    const auto mask_no = d2_no - synth_no;
                    const char* bname = backend == xrfg::D3D12OpticalFlowBackend::nvidia ? "nvidia" : "fidelityfx";
                    std::cout << "SC SPLIT [" << bname << "] with_hud: mask~" << mask_hud
                              << "us synth_x3~" << (synth_hud * 3) << "us (" << synth_hud << "us/out)\n"
                              << "SC SPLIT [" << bname << "] no_hud  : mask~" << mask_no
                              << "us synth_x3~" << (synth_no * 3) << "us (" << synth_no << "us/out)\n";
                }
            }
            xrfg::set_hybrid_hud_fix(false);
            sc_fixture.require_no_debug_errors();
            return 0;
        }
        if (argc>1 && std::string_view(argv[1])=="hybrid-hud-tuning") {
            D3D12WarpFixture tune_fixture(true);
            const auto backend = xrfg::D3D12OpticalFlowBackend::fidelity_fx;
            // 1. DCS daylight green HUD (isoluminant over bright clouds): default 50%/Balanced
            //    must already beat OFF via always-on chroma detection; 85%/Wide must stay strong.
            xrfg::set_hybrid_hud_tuning(50, 1);
            xrfg::set_hybrid_hud_fix(false);
            const auto dcs_off = test_star_citizen_hud_scenario(tune_fixture, ScHudScenario::dcs_daylight_green, backend, false, 3);
            xrfg::set_hybrid_hud_fix(true);
            const auto dcs_def = test_star_citizen_hud_scenario(tune_fixture, ScHudScenario::dcs_daylight_green, backend, false, 3);
            xrfg::set_hybrid_hud_tuning(85, 2);
            const auto dcs_high = test_star_citizen_hud_scenario(tune_fixture, ScHudScenario::dcs_daylight_green, backend, false, 3);
            std::cout << "DCS daylight green | OFF hud=" << dcs_off.hud_mae << " wake=" << dcs_off.wake_mae << " ghost=" << dcs_off.ghost_px
                      << " | DEF(50/Bal) hud=" << dcs_def.hud_mae << " wake=" << dcs_def.wake_mae << " ghost=" << dcs_def.ghost_px
                      << " | HIGH(85/Wide) hud=" << dcs_high.hud_mae << " wake=" << dcs_high.wake_mae << " ghost=" << dcs_high.ghost_px << '\n';
            require(dcs_def.hud_mae < dcs_off.hud_mae * 0.5 && dcs_def.wake_mae < dcs_off.wake_mae * 0.6,
                "Always-on chroma detection must stabilize daylight green HUD at default 50%/Balanced");
            require(dcs_high.hud_mae <= dcs_def.hud_mae + 0.5 && dcs_high.wake_mae <= dcs_def.wake_mae + 0.5,
                "High Strength + Wide margin must keep daylight green HUD clean");

            // 2. DCS daylight cockpit HUD during head + stick turn (always-on cockpit compensation + chroma).
            xrfg::set_hybrid_hud_tuning(50, 1);
            xrfg::set_hybrid_hud_fix(false);
            const auto dcs_cockpit_off = test_star_citizen_hud_scenario(tune_fixture, ScHudScenario::dcs_daylight_cockpit_turn, backend, false, 3);
            xrfg::set_hybrid_hud_fix(true);
            const auto dcs_cockpit_def = test_star_citizen_hud_scenario(tune_fixture, ScHudScenario::dcs_daylight_cockpit_turn, backend, false, 3);
            xrfg::set_hybrid_hud_tuning(85, 2);
            const auto dcs_cockpit_high = test_star_citizen_hud_scenario(tune_fixture, ScHudScenario::dcs_daylight_cockpit_turn, backend, false, 3);
            std::cout << "DCS daylight cockpit turn | OFF hud=" << dcs_cockpit_off.hud_mae << " wake=" << dcs_cockpit_off.wake_mae
                      << " | DEF(50/Bal) hud=" << dcs_cockpit_def.hud_mae << " wake=" << dcs_cockpit_def.wake_mae
                      << " | HIGH(85/Wide) hud=" << dcs_cockpit_high.hud_mae << " wake=" << dcs_cockpit_high.wake_mae << '\n';
            require(dcs_cockpit_def.hud_mae < dcs_cockpit_off.hud_mae * 0.6,
                "Always-on cockpit head-turn compensation + chroma must stabilize daylight cockpit HUD");

            // 3. Wide bloom 6 px skirt: Tight (0) -> Balanced (1) -> Max (3) progressively cuts halo/wake ghosts.
            xrfg::set_hybrid_hud_fix(true);
            xrfg::set_hybrid_hud_tuning(50, 0);
            const auto bloom_tight = test_star_citizen_hud_scenario(tune_fixture, ScHudScenario::wide_bloom_6px, backend, false, 3);
            xrfg::set_hybrid_hud_tuning(50, 1);
            const auto bloom_bal = test_star_citizen_hud_scenario(tune_fixture, ScHudScenario::wide_bloom_6px, backend, false, 3);
            xrfg::set_hybrid_hud_tuning(50, 3);
            const auto bloom_max = test_star_citizen_hud_scenario(tune_fixture, ScHudScenario::wide_bloom_6px, backend, false, 3);
            std::cout << "Wide bloom 6px | Tight halo=" << bloom_tight.halo_mae << " wake=" << bloom_tight.wake_mae << " ghost=" << bloom_tight.ghost_px
                      << " | Bal halo=" << bloom_bal.halo_mae << " wake=" << bloom_bal.wake_mae << " ghost=" << bloom_bal.ghost_px
                      << " | Max halo=" << bloom_max.halo_mae << " wake=" << bloom_max.wake_mae << " ghost=" << bloom_max.ghost_px << '\n';
            require(bloom_max.wake_mae <= bloom_bal.wake_mae && bloom_bal.wake_mae <= bloom_tight.wake_mae,
                "Edge margin Tight -> Balanced -> Max must reduce wide-bloom wake ghosts");

            // 4. DCS moving green horizon bar (+2 px/frame) over fast-moving clouds (+18 px/frame):
            //    moving-stroke tracking must preserve the bar and cut wake ghosts vs OFF.
            xrfg::set_hybrid_hud_tuning(50, 1);
            xrfg::set_hybrid_hud_fix(false);
            const auto dcs_move_off = test_star_citizen_hud_scenario(tune_fixture, ScHudScenario::dcs_moving_horizon_bar, backend, false, 3);
            xrfg::set_hybrid_hud_fix(true);
            const auto dcs_move_def = test_star_citizen_hud_scenario(tune_fixture, ScHudScenario::dcs_moving_horizon_bar, backend, false, 3);
            std::cout << "DCS moving horizon bar (+2px/f over +18px clouds) | OFF hud=" << dcs_move_off.hud_mae
                      << " wake=" << dcs_move_off.wake_mae << " ghost=" << dcs_move_off.ghost_px
                      << " | DEF(50/Bal) hud=" << dcs_move_def.hud_mae << " wake=" << dcs_move_def.wake_mae
                      << " ghost=" << dcs_move_def.ghost_px << '\n';
            require(dcs_move_def.hud_mae < dcs_move_off.hud_mae * 0.50,
                "Moving HUD stroke tracking must preserve a moving green horizon bar over fast-moving clouds");
            require(dcs_move_def.wake_mae < dcs_move_off.wake_mae * 0.85,
                "Moving HUD stroke exclusion must suppress cloud-dragged ghosts");

            // 5. Textured no-HUD false-positive guard across 50% and 85%.
            xrfg::set_hybrid_hud_tuning(50, 1);
            const auto nohud_def = test_star_citizen_hud_scenario(tune_fixture, ScHudScenario::textured_no_hud, backend, false, 3);
            xrfg::set_hybrid_hud_tuning(85, 2);
            const auto nohud_high = test_star_citizen_hud_scenario(tune_fixture, ScHudScenario::textured_no_hud, backend, false, 3);
            std::cout << "Textured no-HUD | DEF wake=" << nohud_def.wake_mae << " | HIGH(85/Wide) wake=" << nohud_high.wake_mae << '\n';
            require(nohud_def.wake_mae < 2.0 && nohud_high.wake_mae < 3.0,
                "High HUD strength must not corrupt moving textured world scenes without a HUD");

            xrfg::set_hybrid_hud_tuning(50, 1);
            xrfg::set_hybrid_hud_fix(false);
            tune_fixture.require_no_debug_errors();
            return 0;
        }
        if (argc>1 && std::string_view(argv[1])=="r19-camera") {
            D3D12WarpFixture camera_fixture(true);
            for (const auto path : {SyntheticCameraPath::flow,SyntheticCameraPath::vectors,SyntheticCameraPath::nvidia,SyntheticCameraPath::native,SyntheticCameraPath::hybrid}) {
                test_synthetic_camera_follows_display_pose(camera_fixture,path,false);
                if (path!=SyntheticCameraPath::native || xrfg::native_dlssg_max_generated_frames(camera_fixture.device())>=2)
                    test_synthetic_camera_follows_display_pose(camera_fixture,path,true);
                // 4X: three generated outputs a pair; native where the GPU makes three.
                if (path!=SyntheticCameraPath::native || xrfg::native_dlssg_max_generated_frames(camera_fixture.device())>=3)
                    test_synthetic_camera_follows_display_pose(camera_fixture,path,false,100,true);
            }
            test_synthetic_camera_follows_display_pose(camera_fixture,SyntheticCameraPath::native,false,67);
            test_synthetic_camera_follows_display_pose(camera_fixture,SyntheticCameraPath::fsr,false);
            camera_fixture.require_no_debug_errors();
            return 0;
        }
#ifdef XRFG_NATIVE_DLSSG
        if (argc > 1 && std::string_view(argv[1]) == "native-resized-eye") {
            if (!native_test_has_supported_nvidia_adapter()) return 77;
            D3D12WarpFixture fixture(true);
            if(xrfg::native_dlssg_max_generated_frames(fixture.device())==0)return 77;
            test_native_dlss_packed_stereo(fixture,false,kFormat,false,nullptr,true);
            fixture.require_no_debug_errors();return 0;
        }
        if (argc > 1 && std::string_view(argv[1]) == "native-dlssg-dynamic-clip") {
            if(!native_test_has_supported_nvidia_adapter())return 77;
            D3D12WarpFixture fixture(true);
            auto& capture=xrfg::manager();
            capture.session=std::make_shared<xrfg::Session>();capture.active_frame=1;
            const auto session=capture.session;
            test_native_dlss_packed_stereo(fixture,false,kFormat,false,nullptr,false,true);
            require(session->native_dlssg_evaluations.size()==2,"dynamic clip needs reset seed and actual pair");
            for(const auto& evaluation:session->native_dlssg_evaluations)
                require(evaluation.near_plane==.2F && evaluation.far_plane==2000.F,
                    "aligned seed and current must use B's clipping distances");
            require(session->native_dlssg_evaluations.front().reset &&
                !session->native_dlssg_evaluations.back().reset,"dynamic clipping did not seed before generation");
            capture.active_frame=0;capture.session.reset();
            test_native_dlss_packed_stereo(fixture,true,kFormat,false,nullptr,false,true);
            fixture.require_no_debug_errors();
            std::cout<<"Dynamic clipping: actual stereo generation, B projection seed, invalid-depth refusal and cropped borders PASS\n";
            return 0;
        }
        if (argc > 1 && std::string_view(argv[1]) == "native-dlssg-capture") {
            if (!native_test_has_supported_nvidia_adapter()) return 77;
            D3D12WarpFixture fixture(true);
            auto& capture = xrfg::manager();
            capture.session = std::make_shared<xrfg::Session>();
            capture.active_frame = 1;
            const auto session = capture.session;
            StereoPattern observed;
            test_native_dlss_packed_stereo(fixture, false, kFormat, false, &observed);
            for (const char* stage : {"dlssg_aligned_previous", "dlssg_seed_motion", "dlssg_seed_depth", "dlssg_packed_current",
                "dlssg_packed_motion", "dlssg_packed_depth", "dlssg_ngx_generated", "dlssg_composed_output"}) {
                const auto found = std::find_if(session->shots.begin(), session->shots.end(),
                    [=](const auto& shot) { return std::string_view(shot->info.stage) == stage; });
                require(found != session->shots.end(), std::string("missing native F8 stage: ") + stage);
                const auto& shot = **found;
                require(SUCCEEDED(shot.status) && shot.fence && shot.fence_value,
                    "native F8 source list was not associated with GPU completion");
                const HANDLE ready = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                require(ready != nullptr, "capture fence event");
                require_hresult(shot.fence->SetEventOnCompletion(shot.fence_value, ready), "capture readback fence");
                const DWORD waited = WaitForSingleObject(ready, 5000);
                CloseHandle(ready);
                require(waited == WAIT_OBJECT_0, "native F8 readback did not complete");
            }
            const auto composed = std::find_if(session->shots.begin(), session->shots.end(),
                [](const auto& shot) { return std::string_view(shot->info.stage) == "dlssg_composed_output"; });
            void* mapped{};
            require_hresult((*composed)->readback->Map(0, nullptr, &mapped), "capture composed map");
            for (UINT eye=0; eye<2; ++eye) for (UINT y=0; y<128; ++y) for (UINT x=0; x<256; ++x) {
                const auto* actual = static_cast<const BYTE*>(mapped) + y*(*composed)->footprint.Footprint.RowPitch + (eye*256+x)*4;
                const auto* pixel = observed[eye].data() + (y*256+x)*4;
                require(std::equal(actual, actual+4, pixel), "captured composed pixels differ from the actual rendered output");
            }
            (*composed)->readback->Unmap(0,nullptr);
            require(session->contracts.size() == 4, "native F8 stereo pose/output contracts missing");
            require(session->native_dlssg_evaluations.size()==2,"native F8 must observe reset and actual pair separately");
            const auto& seed=session->native_dlssg_evaluations.front();
            const auto& pair=session->native_dlssg_evaluations.back();
            require(seed.reset && !pair.reset && seed.index==1 && pair.index==1 && pair.count==1,
                "native F8 reset/multiplier call identity lost");
            const auto motion=std::find_if(session->shots.begin(),session->shots.end(),
                [](const auto& shot){return std::string_view(shot->info.stage)=="dlssg_packed_motion";});
            require(seed.motion_rect[2]==64 && seed.motion_rect[3]==64 &&
                pair.motion_rect[2]==(*motion)->description.Width && pair.motion_rect[3]==(*motion)->description.Height &&
                pair.motion_scale[0]==float((*motion)->description.Width) && pair.motion_scale[1]==float((*motion)->description.Height),
                "native F8 must preserve actual SDK rectangles/scales, not the ingress texture sizes");
            require(seed.color!=pair.color && seed.generated==pair.generated && pair.fov>0 && pair.object_separation>0,
                "native F8 seed precision/output linkage or actual heuristics missing");
            session->directory=std::filesystem::temp_directory_path()/ ("xrfg-native-call-capture-"+std::to_string(GetCurrentProcessId()));
            xrfg::write_session(session);
            std::ifstream parameters(session->directory/"native-dlssg-evaluations.tsv");
            std::string header,row;std::getline(parameters,header);unsigned rows{};
            require(header.find("motion_scale")!=std::string::npos && header.find("clip_to_previous")!=std::string::npos,
                "native F8 exported SDK header missing");
            while(std::getline(parameters,row)) {++rows;require(std::count(row.begin(),row.end(),'\t')==std::count(header.begin(),header.end(),'\t'),"native F8 SDK TSV columns shifted");}
            require(rows==2,"native F8 exported SDK rows missing");
            require(!xrfg::two_frame_capture_claim_dlssg_pair(17), "native F8 duplicate pair was accepted");
            capture.active_frame = 0;
            xrfg::two_frame_capture_native_dlssg_evaluation({});
            require(session->native_dlssg_evaluations.size()==2,"inactive native F8 collected another SDK call");
            capture.session.reset();
            fixture.require_no_debug_errors();
            std::cout << "Native F8 real provider: six GPU stages, exact stereo midpoint pixels, completion fences and four pose contracts passed\n";
            return 0;
        }
        if (argc > 1 && (std::string_view(argv[1]) == "native-dlssg" ||
                std::string_view(argv[1]) == "native-dlssg-late" ||
                std::string_view(argv[1]) == "native-dlssg-core-compat")) {
            if (!native_test_has_supported_nvidia_adapter()) {
                std::cout << "Native DLSS-G test requires a compatible NVIDIA D3D12 adapter\n";
                return 77;
            }
            D3D12WarpFixture fixture(true);
            const bool compat = std::string_view(argv[1]) == "native-dlssg-core-compat";
            if (compat) {
                require(argc == 3, "core compatibility fixture needs an old provider path");
                const auto old = std::filesystem::absolute(argv[2]);
                require(std::filesystem::is_regular_file(old), "old provider fixture is missing");
                const auto dir = old.parent_path(); const wchar_t* paths[]{dir.c_str()};
                const auto logs = trace_dir / L"legacy-core";
                std::filesystem::create_directories(logs);
                NVSDK_NGX_FeatureCommonInfo info{}; info.PathListInfo = {paths, 1};
                require(NVSDK_NGX_SUCCEED(NVSDK_NGX_D3D12_Init_with_ProjectID(
                    "2152e8d8-a3d7-4d4c-88a5-37f740f81036", NVSDK_NGX_ENGINE_TYPE_CUSTOM,
                    "OFXR-Bridge", logs.c_str(), fixture.device(), &info)), "legacy core initialization");
                NVSDK_NGX_Parameter* caps{}; int available{}, init{};
                require(NVSDK_NGX_SUCCEED(NVSDK_NGX_D3D12_GetCapabilityParameters(&caps)), "legacy core caps");
                caps->Get(NVSDK_NGX_Parameter_FrameGeneration_Available, &available);
                caps->Get(NVSDK_NGX_Parameter_FrameGeneration_FeatureInitResult, &init);
                NVSDK_NGX_D3D12_DestroyParameters(caps);
                require(available && static_cast<NVSDK_NGX_Result>(init) == NVSDK_NGX_Result_Success,
                    "fixture must reproduce a core that advertises working FG");
                HMODULE module{};
                require(GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                    old.c_str(), &module), "legacy core did not load the requested game provider");
                std::cout << "Legacy core advertises FG; testing real evaluation refusal/private recovery\n";
                test_native_dlss_packed_stereo(fixture, false, kFormat, true);
                require(NVSDK_NGX_SUCCEED(NVSDK_NGX_D3D12_GetCapabilityParameters(&caps)), "game core still alive");
                caps->Get(NVSDK_NGX_Parameter_FrameGeneration_Available, &available);
                caps->Get(NVSDK_NGX_Parameter_FrameGeneration_FeatureInitResult, &init);
                NVSDK_NGX_D3D12_DestroyParameters(caps);
                require(available && static_cast<NVSDK_NGX_Result>(init) == NVSDK_NGX_Result_Success,
                    "private recovery altered the game's core capability ownership");
                fixture.require_no_debug_errors();
                std::cout << "Legacy core refusal/private recovery and actual stereo midpoint pixels passed\n";
                return 0;
            }
            const bool late=std::string_view(argv[1])=="native-dlssg-late";
            if(late) {
                const auto logs=std::filesystem::temp_directory_path()/ ("ofxr-late-ngx-"+std::to_string(GetCurrentProcessId()));
                std::filesystem::create_directories(logs/L"empty");
                const auto empty=logs/L"empty";const wchar_t* paths[]{empty.c_str()};
                NVSDK_NGX_FeatureCommonInfo info{};info.PathListInfo={paths,1};
                require(NVSDK_NGX_SUCCEED(NVSDK_NGX_D3D12_Init_with_ProjectID(
                    "2152e8d8-a3d7-4d4c-88a5-37f740f81036",NVSDK_NGX_ENGINE_TYPE_CUSTOM,"OFXR-Bridge",
                    logs.c_str(),fixture.device(),&info)),"late fixture first initialization");
                NVSDK_NGX_Parameter* caps{};int available=1,init=0;
                require(NVSDK_NGX_SUCCEED(NVSDK_NGX_D3D12_GetCapabilityParameters(&caps)),"late first caps");
                caps->Get(NVSDK_NGX_Parameter_FrameGeneration_Available,&available);
                caps->Get(NVSDK_NGX_Parameter_FrameGeneration_FeatureInitResult,&init);
                NVSDK_NGX_D3D12_DestroyParameters(caps);
                require(!available && static_cast<NVSDK_NGX_Result>(init)==NVSDK_NGX_Result_FAIL_FeatureNotFound,
                    "late fixture did not reproduce original FeatureNotFound");
                require(argc==3,"late fixture needs its laboratory provider source");
                wchar_t exe[32768]{};GetModuleFileNameW(nullptr,exe,32768);
                std::filesystem::copy_file(argv[2],std::filesystem::path(exe).parent_path()/L"nvngx_dlssg.dll");
                std::cout<<"First core initialization reproduced FeatureNotFound; entering private late recovery\n";
            }
            if (xrfg::native_dlssg_max_generated_frames(fixture.device()) == 0) {
                require(!late,"late native provider recovery failed");
                std::cout << "Native DLSS-G unavailable on the installed adapter/driver/runtime\n";
                return 77;
            }
            test_native_dlss_packed_stereo(fixture, false);
            test_native_dlss_nvidia_prime(fixture);
            test_native_counter_bypass(fixture);
            test_native_dlss_packed_stereo(fixture, true);
            test_native_dlss_packed_stereo(fixture, false, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
            test_native_dlss_packed_stereo(fixture, true, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB);
            test_native_dlss_reseeds_only_for_camera_motion(fixture);
            if(late) {
                NVSDK_NGX_Parameter* caps{};int available=1,init=0;
                require(NVSDK_NGX_SUCCEED(NVSDK_NGX_D3D12_GetCapabilityParameters(&caps)),"late core still alive");
                caps->Get(NVSDK_NGX_Parameter_FrameGeneration_Available,&available);
                caps->Get(NVSDK_NGX_Parameter_FrameGeneration_FeatureInitResult,&init);
                NVSDK_NGX_D3D12_DestroyParameters(caps);
                require(!available && static_cast<NVSDK_NGX_Result>(init)==NVSDK_NGX_Result_FAIL_FeatureNotFound,
                    "private FG changed core capability ownership");
            }
            fixture.require_no_debug_errors();
            std::cout << "Native DLSS-G packed stereo/cropped/sRGB/reseed GPU tests passed\n";
            return 0;
        }
#endif
#ifdef OFXR_TEST_DJULES_ROUTE
        if (argc>1 && std::string_view(argv[1])=="djules-extra") {
            D3D12WarpFixture fixture; test_djules_extra_output(fixture); return 0;
        }
#endif
        if (argc > 1 && std::string_view(argv[1]) == "native-unsupported") {
            D3D12WarpFixture fixture;
            require(xrfg::native_dlssg_max_generated_frames(fixture.device())==0,
                "software adapter admitted native frame generation");
            require_hresult(fixture.device()->GetDeviceRemovedReason(),"unsupported native probe removed device");
            fixture.require_no_debug_errors();
            std::cout<<"Unsupported WARP adapter: native refusal, no GPU errors, real-frame path intact\n";
            return 0;
        }
        if (argc > 1 && std::string_view(argv[1]) == "packed-game-vectors") {
            const bool nvidia=argc>2 && std::string_view(argv[2])=="nvidia";
            D3D12WarpFixture fixture(nvidia);
            test_dlss_motion_vector_gpu_ingress(fixture,nvidia?xrfg::D3D12OpticalFlowBackend::nvidia:
                xrfg::D3D12OpticalFlowBackend::fidelity_fx,true);
            fixture.require_no_debug_errors();
            std::cout<<"Packed game vectors: both eyes consumed, opposite motion, output-space scaling and work-slot reuse passed\n";
            return 0;
        }
        if (argc > 1 && std::string_view(argv[1]) == "hdr-swapchain-formats") {
            D3D12WarpFixture fixture;
            test_hdr_swapchain_formats(fixture);
            std::cout << "D3D12 HDR/10-bit typeless swapchain format tests passed\n";
            return 0;
        }
        if (argc > 1 && std::string_view(argv[1]) == "release-bound-guides") {
            D3D12WarpFixture fixture;
            test_release_bound_dlss_guides(fixture);
            test_hybrid_eye_identity_from_order(fixture);
            test_eye_order_measurement_on_gpu(fixture);
            test_view_placed_dlss_guides(fixture);
            test_hybrid_foveated_inset_sharp_edge(fixture);
            test_enlarged_dlss_guides(fixture);
            fixture.require_no_debug_errors();
            return 0;
        }
        if (argc > 1 && std::string_view(argv[1]) == "foveated-inset") {
            D3D12WarpFixture fixture;
            test_view_placed_dlss_guides(fixture);
            test_hybrid_foveated_inset_sharp_edge(fixture);
            test_hybrid_double_occlusion_and_silhouette_graze(fixture);
            fixture.require_no_debug_errors();
            return 0;
        }
        if (argc > 1 && std::string_view(argv[1]) == "hybrid-repro") {
            D3D12WarpFixture fixture;
            test_hybrid_skyrim_and_viewmodel_repro(fixture);
            fixture.require_no_debug_errors();
            return 0;
        }
        if (argc > 1 && std::string_view(argv[1]) == "aligned-packed-guides") {
            D3D12WarpFixture fixture;
            test_aligned_packed_dlss_guides(fixture);
            fixture.require_no_debug_errors();
            return 0;
        }
        if(argc>1&&std::string_view(argv[1])=="gta-origin-continuity") {
            D3D12WarpFixture fixture;test_gta_origin_continuity(fixture);fixture.require_no_debug_errors();return 0;
        }
        if (argc > 1 && std::string_view(argv[1]) == "gta-reset-origins") {
            D3D12WarpFixture fixture;
            test_luke_interleaved_origins(fixture,2,true);
            fixture.require_no_debug_errors();
            return 0;
        }
        if (argc > 1 && std::string_view(argv[1]) == "protected-guides") {
            D3D12WarpFixture fixture;
            test_public_video_allocation_owner(fixture);
            test_protected_guide_snapshots(fixture);
            test_luke_multi_handle_origins(fixture);
            test_luke_interleaved_origins(fixture,1);
            test_luke_interleaved_origins(fixture,2);
            test_luke_production_camera_units(fixture);
            fixture.require_no_debug_errors();
            return 0;
        }
        if(argc>1&&std::string_view(argv[1])=="aer-first-stream") {
            D3D12WarpFixture fixture(true);test_aer_first_stream(fixture);return 0;
        }
        if(argc>1&&std::string_view(argv[1])=="independent-projection-queues") {
            D3D12WarpFixture fixture;test_independent_projection_queues(fixture);return 0;
        }
        if(argc>1&&std::string_view(argv[1])=="rdr2-interleaved") {
            D3D12WarpFixture fixture;
            test_luke_interleaved_origins(fixture,1,false,true);
            test_luke_interleaved_origins(fixture,2,false,true);
            fixture.require_no_debug_errors();
            std::cout<<"RDR2 two native eye handles: exact cross-handle history, GPU snapshots and calibration PASS\n";
            return 0;
        }
        if(argc>1 && std::string_view(argv[1])=="copy-deferred") {
            D3D12WarpFixture fixture;
            test_copy_only_afw_transport(fixture,xrfg::D3D12OpticalFlowBackend::fidelity_fx,true);
            test_copy_only_afw_transport(fixture,xrfg::D3D12OpticalFlowBackend::nvidia,true);
            fixture.require_no_debug_errors();
            std::cout<<"Deferred AFW copy: WARP without OFA, blocked ownership, exact stereo pixels, live fallback and monotonic upgrade fence PASS\n";return 0;
        }
        if (argc > 1 && std::string_view(argv[1]) == "ordered-history") {
            D3D12WarpFixture fixture;
            test_ordered_history_reader(fixture);
            test_capture_is_async_and_consumer_fence_blocks_reuse(fixture);
            fixture.require_no_debug_errors();
            std::cout << "Ordered retained-eye reader: GPU dependency, cancellation, exclusive lease and pixels PASS\n";
            return 0;
        }
        if (argc > 1 && std::string_view(argv[1]) == "direct-history-no-current") {
            D3D12WarpFixture fixture;
            {
                constexpr UINT kW = 64, kH = 64;
                std::array<ComPtr<ID3D12Resource>, 2> sources{
                    create_source_texture(fixture, kW, kH),
                    create_source_texture(fixture, kW, kH),
                };
                std::array<ComPtr<ID3D12Resource>, 1> synthetics{
                    create_source_texture(fixture, kW, kH),
                };
                std::array<ID3D12Resource*, 2> source_ptrs{sources[0].Get(), sources[1].Get()};
                std::array<ID3D12Resource*, 1> synth_ptrs{synthetics[0].Get()};
                auto history = std::make_shared<xrfg::D3D12SwapchainHistory>();
                require(operation_succeeded(history->initialize(
                    fixture.device(), fixture.queue(), source_ptrs, D3D12_RESOURCE_STATE_RENDER_TARGET)),
                    "direct-history synth: history init failed");
                xrfg::D3D12FrameSynthesizer synthesizer;
                require(operation_succeeded(synthesizer.initialize(
                    fixture.device(), fixture.queue(), history,
                    std::span<ID3D12Resource* const>{},
                    std::span<ID3D12Resource* const>(synth_ptrs.data(), synth_ptrs.size()),
                    kFormat, D3D12_RESOURCE_STATE_RENDER_TARGET,
                    xrfg::D3D12OpticalFlowBackend::fidelity_fx)),
                    "direct-history synth: empty current_destinations initialize failed");
                const StereoPattern pat_a = translated_motion_pattern(kW, kH, {0, 0});
                const StereoPattern pat_b = translated_motion_pattern(kW, kH, {4, 0});
                upload_pattern(fixture, sources[0].Get(), pat_a);
                upload_pattern(fixture, sources[1].Get(), pat_b);
                auto views = make_reprojection_views();
                for (auto& v : views) {
                    v.image_rect = {0, 0, kW, kH};
                }
                xrfg::D3D12HistoryCaptureTicket cap_a{};
                require(operation_succeeded(history->capture(0, &cap_a)) && operation_succeeded(history->commit(cap_a)),
                    "direct-history synth: capture A failed");
                require(operation_succeeded(history->pin_capture(cap_a)), "direct-history synth: pin A failed");
                ComPtr<ID3D12Resource> pinned_a;
                ComPtr<ID3D12Fence> pinned_fence;
                require(operation_succeeded(history->resolve_pinned_resource(cap_a, pinned_a.GetAddressOf(), pinned_fence.GetAddressOf())) &&
                    pinned_a != nullptr && pinned_fence != nullptr &&
                    (pinned_a->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS) != 0,
                    "direct-history synth: pinned history resource missing ALLOW_SIMULTANEOUS_ACCESS");
                xrfg::D3D12FrameSynthesisTicket prime{};
                require_hresult(synthesizer.submit_prime(cap_a, views, 0, &prime),
                    "direct-history synth: submit_prime with empty current_destinations");
                require_frame_start_gate(synthesizer, "direct-history synth: wait prime");
                history->unpin_capture(cap_a);
                xrfg::D3D12HistoryCaptureTicket cap_b{};
                require_hresult(history->capture(1, &cap_b), "direct-history synth: capture B");
                require_hresult(history->commit(cap_b), "direct-history synth: commit B");
                require_hresult(history->pin_capture(cap_b), "direct-history synth: pin B");
                xrfg::D3D12FrameSynthesisTicket pair{};
                require_hresult(synthesizer.submit_pair(cap_b, views, views, 0, 0, &pair),
                    "direct-history synth: submit_pair with empty current_destinations");
                require_frame_start_gate(synthesizer, "direct-history synth: wait pair");
                history->unpin_capture(cap_b);
                require_hresult(synthesizer.wait_for_idle(), "direct-history synth: wait_for_idle");
                require_hresult(history->wait_for_idle(), "direct-history synth: history idle");
            }
            fixture.require_no_debug_errors();
            std::cout << "Direct-history empty current_destinations synthesis test passed\n";
            return 0;
        }
        if (argc > 1 && std::string_view(argv[1]) == "copy-only") {
            D3D12WarpFixture fixture;
            test_copy_only_afw_transport(fixture);
            fixture.require_no_debug_errors();
            std::cout << "D3D12 WARP copy-only AFW transport/fence/lease test passed\n";
            return 0;
        }
        if (GetEnvironmentVariableA("XRFG_TEST_NVIDIA_QUALITY", nullptr, 0)) {
            run_nvidia_fast_controls();
            return 0;
        }
        D3D12WarpFixture fixture;
        test_cinema_color_contract(fixture);
        test_srgb_synthesis_preserves_brightness(fixture);
        test_fsr_generated_array_follows_color_extent(fixture);
        test_stereo_capture_ring(fixture);
        test_capture_is_async_and_consumer_fence_blocks_reuse(fixture);
        test_ordered_history_reader(fixture);
        test_depth_capture_path(fixture);
        test_depth_private_history_allows_shader_resource_views(fixture);
        test_copy_only_afw_transport(fixture);
        test_rolling_frame_synthesizer(fixture);
        test_double_wide_single_slice_views(fixture);
        test_stereo_motion_synthesis_beats_same_pixel_blend(fixture);
        test_dlss_motion_vector_stereo_stream_pairing(fixture);
        test_dlss_motion_vector_per_eye_swapchains(fixture);
        test_guide_composer(fixture);
        test_dlss_motion_vector_occlusion_edges(fixture, VectorScene::occlusion);
        test_dlss_motion_vector_occlusion_edges(fixture, VectorScene::overlay);
        test_dlss_motion_vector_occlusion_edges(fixture, VectorScene::fade);
        test_dlss_motion_vector_submission_handoff(fixture);
        test_dlss_motion_vector_gpu_ingress(fixture);
        test_rotation_aware_synthesis_beats_uncompensated_flow(fixture);
        fixture.require_no_debug_errors();
        std::array<char, 8> nvidia_test{};
        const DWORD nvidia_test_length = GetEnvironmentVariableA(
            "XRFG_TEST_NVIDIA",
            nvidia_test.data(),
            static_cast<DWORD>(nvidia_test.size()));
        if (nvidia_test_length == 1 && nvidia_test[0] == '1') {
            xrfg::D3D12NvidiaOpticalFlowOptions nvidia_options;
            std::array<char, 16> preset{};
            const DWORD preset_length = GetEnvironmentVariableA(
                "XRFG_TEST_NVIDIA_PRESET",
                preset.data(),
                static_cast<DWORD>(preset.size()));
            if (preset_length == 4 && _stricmp(preset.data(), "slow") == 0) {
                nvidia_options.preset =
                    xrfg::D3D12NvidiaPerformancePreset::slow;
            } else if (preset_length == 4 && _stricmp(preset.data(), "fast") == 0) {
                nvidia_options.preset =
                    xrfg::D3D12NvidiaPerformancePreset::fast;
            }
            std::array<char, 8> input_scale{};
            const DWORD input_scale_length = GetEnvironmentVariableA(
                "XRFG_TEST_NVIDIA_INPUT_SCALE",
                input_scale.data(),
                static_cast<DWORD>(input_scale.size()));
            if (input_scale_length == 3 &&
                std::string_view(input_scale.data(), input_scale_length) == "100") {
                nvidia_options.input_scale = xrfg::D3D12NvidiaInputScale::full;
            } else if (input_scale_length == 2 &&
                std::string_view(input_scale.data(), input_scale_length) ==
                    "75") {
                nvidia_options.input_scale =
                    xrfg::D3D12NvidiaInputScale::three_quarter;
            } else if (input_scale_length == 2 &&
                       std::string_view(
                           input_scale.data(), input_scale_length) == "50") {
                nvidia_options.input_scale =
                    xrfg::D3D12NvidiaInputScale::half;
            }
            std::array<char, 8> bidirectional{};
            const DWORD bidirectional_length = GetEnvironmentVariableA(
                "XRFG_TEST_NVIDIA_BIDIRECTIONAL",
                bidirectional.data(),
                static_cast<DWORD>(bidirectional.size()));
            nvidia_options.bidirectional = bidirectional_length == 1 &&
                bidirectional[0] == '1';
            D3D12WarpFixture nvidia_fixture(true);
            test_srgb_synthesis_preserves_brightness(nvidia_fixture,
                xrfg::D3D12OpticalFlowBackend::nvidia);
            test_stereo_motion_synthesis_beats_same_pixel_blend(
                nvidia_fixture,
                xrfg::D3D12OpticalFlowBackend::nvidia,
                true,
                nvidia_options);
            test_double_wide_single_slice_views(
                nvidia_fixture,
                xrfg::D3D12OpticalFlowBackend::nvidia,
                nvidia_options);
            test_rotation_aware_synthesis_beats_uncompensated_flow(
                nvidia_fixture,
                xrfg::D3D12OpticalFlowBackend::nvidia,
                nvidia_options);
            test_dlss_motion_vector_gpu_ingress(
                nvidia_fixture,
                xrfg::D3D12OpticalFlowBackend::nvidia);
            nvidia_fixture.require_no_debug_errors();
            std::cout << "D3D12 NVIDIA OFA synthesis test passed\n";
        }
        std::array<char, 8> nvidia_cropped_test{};
        const DWORD nvidia_cropped_test_length = GetEnvironmentVariableA(
            "XRFG_TEST_NVIDIA_CROPPED",
            nvidia_cropped_test.data(),
            static_cast<DWORD>(nvidia_cropped_test.size()));
        if (nvidia_cropped_test_length == 1 &&
            nvidia_cropped_test[0] == '1') {
            D3D12WarpFixture nvidia_cropped_fixture(true);
            test_rotation_aware_synthesis_beats_uncompensated_flow(
                nvidia_cropped_fixture,
                xrfg::D3D12OpticalFlowBackend::nvidia);
            nvidia_cropped_fixture.require_no_debug_errors();
            std::cout << "D3D12 NVIDIA OFA cropped synthesis test passed\n";
        }
        std::array<char, 8> hardware_repeat_test{};
        const DWORD hardware_repeat_test_length = GetEnvironmentVariableA(
            "XRFG_TEST_HARDWARE_REPEAT",
            hardware_repeat_test.data(),
            static_cast<DWORD>(hardware_repeat_test.size()));
        if (hardware_repeat_test_length == 1 &&
            hardware_repeat_test[0] == '1') {
            D3D12WarpFixture hardware_repeat_fixture(true);
            test_stereo_motion_synthesis_beats_same_pixel_blend(
                hardware_repeat_fixture,
                xrfg::D3D12OpticalFlowBackend::fidelity_fx,
                true);
            hardware_repeat_fixture.require_no_debug_errors();
            std::cout << "D3D12 hardware repeated-capture test passed\n";
        }
        std::cout << "D3D12 WARP asynchronous history/synthesis tests passed (embedded DLSS guide contract)\n";
        if (trace_test) {
            const auto path = xrfg::bridge_flight_logger().log_path();
            std::ifstream input(path);
            const std::string contents{std::istreambuf_iterator<char>(input), {}};
            require(contents.find("op=history_capture result=0") != std::string::npos,
                "successful GPU capture breadcrumb missing");
            require(contents.find("op=history_capture result=-2147024726") != std::string::npos,
                "busy capture HRESULT breadcrumb missing");
            require(contents.find("op=gpu_fence_snapshot result=2") != std::string::npos,
                "consumer fence snapshot missing");
            if (std::getenv("XRFG_TEST_NVIDIA")) {
                require(contents.find("op=nvidia_eye_execute result=0") != std::string::npos &&
                    contents.find("op=nvidia_composite_submit result=0") != std::string::npos &&
                    contents.find("op=gpu_fence_snapshot result=6") != std::string::npos,
                    "NVIDIA submission/completion breadcrumbs missing");
            }
            xrfg::bridge_flight_logger().shutdown();
            input.close();
            std::filesystem::remove_all(trace_dir);
        }
        return EXIT_SUCCESS;
    } catch (const std::exception& error) {
        std::cerr << "D3D12 WARP asynchronous history/synthesis test failed: "
                  << error.what() << '\n';
        return EXIT_FAILURE;
    }
}
