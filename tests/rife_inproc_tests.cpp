#include "../src/d3d12/rife_airframe_inproc.hpp"
#include "xrfg/d3d12_rife.hpp"
#include "xrfg/bridge_flight_logger.hpp"

#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void require_hr(HRESULT hr, const char* message) {
    if (FAILED(hr)) {
        std::ostringstream oss;
        oss << message << " (hr=0x" << std::hex << static_cast<std::uint32_t>(hr) << ")";
        throw std::runtime_error(oss.str());
    }
}

template <class T>
void write_le(std::vector<std::byte>& data, std::size_t offset, T value) {
    require(offset + sizeof(T) <= data.size(), "write_le out of bounds");
    std::memcpy(data.data() + offset, &value, sizeof(T));
}

std::vector<std::byte> make_synthetic_pe64() {
    std::vector<std::byte> pe(512, std::byte{0});
    write_le<std::uint16_t>(pe, 0x00, 0x5A4D);      // MZ
    write_le<std::uint32_t>(pe, 0x3C, 0x80);        // e_lfanew
    write_le<std::uint32_t>(pe, 0x80, 0x00004550);  // PE\0\0
    write_le<std::uint16_t>(pe, 0x80 + 24, 0x20B);  // PE32+
    write_le<std::uint32_t>(pe, 0x80 + 24 + 108, 16);  // NumberOfRvaAndSizes
    // Payload bytes after headers.
    for (std::size_t i = 0x180; i < pe.size(); ++i) {
        pe[i] = static_cast<std::byte>((i * 37U + 13U) & 0xFFU);
    }
    return pe;
}

void test_pe_authenticode_verification() {
    using namespace xrfg::rife_inproc;

    auto pe = make_synthetic_pe64();
    std::string raw_hex, auth_hex;
    bool has_sec = true;
    require(sha256_hex(pe, raw_hex), "raw sha256");
    require(pe_authenticode_sha256_hex(pe, auth_hex, &has_sec), "pe auth sha256");
    require(!has_sec, "unsigned PE must not report security directory");
    require(verify_airframe_dll_bytes(pe, raw_hex.c_str(), auth_hex.c_str()),
            "unsigned PE must pass verification");

    // Simulate Authenticode signing: update CheckSum, set security directory at
    // EOF, and append a mock PKCS#7 certificate blob.
    auto signed_pe = pe;
    const std::uint32_t cert_offset = static_cast<std::uint32_t>(signed_pe.size());
    const std::uint32_t cert_size = 128;
    write_le<std::uint32_t>(signed_pe, 0x80 + 24 + 64, 0x12345678U);  // CheckSum
    write_le<std::uint32_t>(signed_pe, 0x80 + 24 + 112 + 32, cert_offset);
    write_le<std::uint32_t>(signed_pe, 0x80 + 24 + 112 + 36, cert_size);
    signed_pe.resize(cert_offset + cert_size, std::byte{0xAB});

    std::string signed_auth_hex;
    require(pe_authenticode_sha256_hex(signed_pe, signed_auth_hex, &has_sec),
            "signed PE auth sha256");
    require(has_sec, "signed PE must report security directory");
    require(signed_auth_hex == auth_hex, "signed PE Authenticode digest must match unsigned");
    require(verify_airframe_dll_bytes(signed_pe, raw_hex.c_str(), auth_hex.c_str()),
            "Authenticode-signed PE must pass verification");

    // Tampering with executable payload inside signed PE must fail.
    auto tampered = signed_pe;
    tampered[0x190] ^= std::byte{0x01};
    require(!verify_airframe_dll_bytes(tampered, raw_hex.c_str(), auth_hex.c_str()),
            "tampered signed PE must fail verification");

    // Trailing garbage after certificate table must fail.
    auto trailing = signed_pe;
    trailing.push_back(std::byte{0xFF});
    require(!verify_airframe_dll_bytes(trailing, raw_hex.c_str(), auth_hex.c_str()),
            "trailing bytes after security directory must fail verification");

    // Unsigned PE with altered checksum must fail raw SHA-256 check.
    auto bad_checksum = pe;
    write_le<std::uint32_t>(bad_checksum, 0x80 + 24 + 64, 0xDEADBEEFU);
    require(!verify_airframe_dll_bytes(bad_checksum, raw_hex.c_str(), auth_hex.c_str()),
            "unsigned PE with modified checksum must fail raw hash");

    // Non-zero security VA with zero size must fail.
    auto bad_dir = pe;
    write_le<std::uint32_t>(bad_dir, 0x80 + 24 + 112 + 32, 0x100U);
    require(!verify_airframe_dll_bytes(bad_dir, raw_hex.c_str(), auth_hex.c_str()),
            "non-zero security VA with zero size must fail");

    // Verify SM compute-capability dispatch table (2.0.7 FP8 vs 2.0.6 FP16).
    require(select_airframe_precision(7, 5, true, false) == AirFramePrecision::unsupported, "sm_75 unsupported");
    require(select_airframe_precision(8, 0, true, false) == AirFramePrecision::unsupported, "sm_80 unsupported");
    require(select_airframe_precision(8, 6, true, false) == AirFramePrecision::fp16, "sm_86 RTX 30 -> 2.0.6 FP16");
    require(select_airframe_precision(8, 9, true, false) == AirFramePrecision::fp8, "sm_89 RTX 40 -> 2.0.7 FP8");
    require(select_airframe_precision(8, 9, false, false) == AirFramePrecision::fp16, "sm_89 no fp8 -> 2.0.6 FP16");
    require(select_airframe_precision(8, 9, true, true) == AirFramePrecision::fp16, "sm_89 force_fp16 -> 2.0.6 FP16");
    require(select_airframe_precision(12, 0, true, false) == AirFramePrecision::fp8, "sm_120 RTX 50 -> 2.0.7 FP8");
    require(select_airframe_precision(12, 0, true, true) == AirFramePrecision::fp16, "sm_120 force_fp16 -> 2.0.6 FP16");
    require(select_airframe_precision(9, 0, true, false) == AirFramePrecision::fp16, "sm_90 -> 2.0.6 FP16 PTX fallback");
    require(select_airframe_precision(12, 1, true, false) == AirFramePrecision::fp16, "sm_121 -> 2.0.6 FP16 PTX fallback");

    std::cout << "PE_AUTHENTICODE_AND_SM_DISPATCH_UNIT PASS\n";
}

#if defined(_M_X64) || defined(__x86_64__)

class ScopedAirFrameIni {
public:
    explicit ScopedAirFrameIni(const std::filesystem::path& airframe_dir) {
        wchar_t exe[32768]{};
        GetModuleFileNameW(nullptr, exe, 32768);
        path_ = std::filesystem::path(exe).parent_path() / L"ofxr_bridge.ini";
        if (std::filesystem::exists(path_)) {
            std::ifstream in(path_, std::ios::binary);
            previous_ = std::string(std::istreambuf_iterator<char>(in), {});
        }
        const auto utf8 = std::filesystem::absolute(airframe_dir).generic_u8string();
        std::ofstream out(path_, std::ios::binary | std::ios::trunc);
        out << "[ofxr]\nrife_airframe_dir=";
        out.write(reinterpret_cast<const char*>(utf8.data()), static_cast<std::streamsize>(utf8.size()));
        out << "\n";
        require(static_cast<bool>(out), "write ofxr_bridge.ini");
    }
    ~ScopedAirFrameIni() {
        if (previous_) {
            std::ofstream out(path_, std::ios::binary | std::ios::trunc);
            out << *previous_;
        } else {
            std::error_code ec;
            std::filesystem::remove(path_, ec);
        }
    }
private:
    std::filesystem::path path_;
    std::optional<std::string> previous_;
};

void test_real_airframe_dll_signing_parity(const std::filesystem::path& airframe_dir) {
    using namespace xrfg::rife_inproc;
    auto check_pair = [](const std::filesystem::path& dll_path,
                         const std::filesystem::path& wgt_path,
                         const char* raw_sha,
                         const char* auth_sha,
                         const char* wgt_sha,
                         const char* label) {
        require(verify_airframe_dll_file(dll_path, raw_sha, auth_sha), label);
        require(verify_raw_asset_file(wgt_path, wgt_sha), label);

        std::ifstream in(dll_path, std::ios::binary | std::ios::ate);
        const auto sz = in.tellg();
        require(sz > 0, "read real dll size");
        std::vector<std::byte> bytes(static_cast<std::size_t>(sz));
        in.seekg(0);
        require(static_cast<bool>(in.read(reinterpret_cast<char*>(bytes.data()), sz)), "read real dll");

        // Simulate Authenticode signing and verify the PE digest still passes.
        std::uint32_t pe{};
        std::memcpy(&pe, bytes.data() + 0x3C, 4);
        const std::uint32_t cert_va = static_cast<std::uint32_t>(bytes.size());
        const std::uint32_t cert_sz = 256;
        write_le<std::uint32_t>(bytes, pe + 24 + 64, 0xCAFEBABEU);
        write_le<std::uint32_t>(bytes, pe + 24 + 112 + 32, cert_va);
        write_le<std::uint32_t>(bytes, pe + 24 + 112 + 36, cert_sz);
        bytes.resize(cert_va + cert_sz, std::byte{0x5A});
        require(verify_airframe_dll_bytes(bytes, raw_sha, auth_sha),
                "simulated-signed real airframexr_rife.dll must pass");
    };

    check_pair(airframe_dir / L"airframexr_rife.dll",
               airframe_dir / L"rife44.afxw",
               kAirFrameFp16DllRawSha256,
               kAirFrameFp16DllAuthenticodeSha256,
               kAirFrameFp16WeightsSha256,
               "real 2.0.6 FP16 asset verification");

    if (std::filesystem::is_regular_file(airframe_dir / L"fp8" / L"airframexr_rife.dll")) {
        check_pair(airframe_dir / L"fp8" / L"airframexr_rife.dll",
                   airframe_dir / L"fp8" / L"rife44.afxw",
                   kAirFrameFp8DllRawSha256,
                   kAirFrameFp8DllAuthenticodeSha256,
                   kAirFrameFp8WeightsSha256,
                   "real 2.0.7 FP8 asset verification");
    }

    std::cout << "REAL_DLL_AUTHENTICODE_PARITY PASS\n";
}

struct GpuFixture {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    HANDLE event{};
    std::uint64_t fence_value{};
    LUID luid{};

    explicit GpuFixture(bool enable_debug = true) {
        if (enable_debug) {
            ComPtr<ID3D12Debug> debug;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) {
                debug->EnableDebugLayer();
            }
        }
        ComPtr<IDXGIFactory6> factory;
        require_hr(CreateDXGIFactory1(IID_PPV_ARGS(&factory)), "CreateDXGIFactory1");
        ComPtr<IDXGIAdapter1> chosen;
        for (UINT i = 0;; ++i) {
            ComPtr<IDXGIAdapter1> adapter;
            if (factory->EnumAdapters1(i, &adapter) == DXGI_ERROR_NOT_FOUND) break;
            DXGI_ADAPTER_DESC1 desc{};
            adapter->GetDesc1(&desc);
            if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) != 0) continue;
            if (desc.VendorId == 0x10DE) {
                chosen = adapter;
                luid = desc.AdapterLuid;
                break;
            }
        }
        if (!chosen) throw std::runtime_error("SKIP_NO_NVIDIA_ADAPTER");
        require_hr(D3D12CreateDevice(chosen.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)),
                   "D3D12CreateDevice");
        D3D12_COMMAND_QUEUE_DESC qd{};
        qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
        require_hr(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "CreateCommandQueue");
        require_hr(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence");
        event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        require(event != nullptr, "CreateEventW");
    }
    ~GpuFixture() {
        if (event) CloseHandle(event);
    }

    void wait_queue(ID3D12CommandQueue* q) {
        const auto v = ++fence_value;
        require_hr(q->Signal(fence.Get(), v), "Signal");
        require_hr(fence->SetEventOnCompletion(v, event), "SetEventOnCompletion");
        require(WaitForSingleObject(event, 30000) == WAIT_OBJECT_0, "GPU wait timeout");
    }

    ComPtr<ID3D12Resource> create_tex(UINT w, UINT h, UINT slices) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        rd.Width = w;
        rd.Height = h;
        rd.DepthOrArraySize = static_cast<UINT16>(slices);
        rd.MipLevels = 1;
        rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rd.SampleDesc.Count = 1;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        ComPtr<ID3D12Resource> res;
        require_hr(device->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET,
            nullptr, IID_PPV_ARGS(&res)), "CreateCommittedResource");
        return res;
    }

    void fill_pattern(ID3D12Resource* res, UINT shift_x, UINT eye_offset) {
        const auto desc = res->GetDesc();
        const UINT slices = desc.DepthOrArraySize;
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = slices;
        ComPtr<ID3D12DescriptorHeap> rtvs;
        require_hr(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtvs)), "CreateDescriptorHeap");
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> list;
        require_hr(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)), "CreateCommandAllocator");
        require_hr(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list)), "CreateCommandList");

        const UINT inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
        for (UINT s = 0; s < slices; ++s) {
            D3D12_RENDER_TARGET_VIEW_DESC rv{};
            rv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            rv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
            rv.Texture2DArray.FirstArraySlice = s;
            rv.Texture2DArray.ArraySize = 1;
            auto h = rtvs->GetCPUDescriptorHandleForHeapStart();
            h.ptr += s * inc;
            device->CreateRenderTargetView(res, &rv, h);
            const float bg[4]{0.1F + 0.12F * (s + eye_offset), 0.2F, 0.35F, 1.F};
            const float fg[4]{0.85F, 0.3F + 0.1F * s, 0.15F, 1.F};
            list->ClearRenderTargetView(h, bg, 0, nullptr);
            const LONG x = static_cast<LONG>(desc.Width / 4 + shift_x);
            const D3D12_RECT rect{x, static_cast<LONG>(desc.Height / 4),
                                  x + static_cast<LONG>(desc.Width / 3),
                                  static_cast<LONG>(desc.Height * 3 / 4)};
            list->ClearRenderTargetView(h, fg, 1, &rect);
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON};
        list->ResourceBarrier(1, &b);
        require_hr(list->Close(), "Close");
        ID3D12CommandList* raw = list.Get();
        queue->ExecuteCommandLists(1, &raw);
        wait_queue(queue.Get());
    }

    std::vector<std::uint8_t> readback(ID3D12Resource* res) {
        const auto desc = res->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT num_rows{};
        UINT64 row_size{}, total{};
        device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, &num_rows, &row_size, &total);

        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_READBACK;
        D3D12_RESOURCE_DESC bd{};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bd.Width = total;
        bd.Height = 1;
        bd.DepthOrArraySize = 1;
        bd.MipLevels = 1;
        bd.SampleDesc.Count = 1;
        bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> rb;
        require_hr(device->CreateCommittedResource(
            &hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr, IID_PPV_ARGS(&rb)), "readback buffer");

        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12GraphicsCommandList> list;
        require_hr(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc)), "rb alloc");
        require_hr(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list)), "rb list");

        D3D12_RESOURCE_BARRIER to_src{};
        to_src.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_src.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                             D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1, &to_src);
        D3D12_TEXTURE_COPY_LOCATION src_loc{res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX, {0}};
        D3D12_TEXTURE_COPY_LOCATION dst_loc{rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT, {fp}};
        list->CopyTextureRegion(&dst_loc, 0, 0, 0, &src_loc, nullptr);
        D3D12_RESOURCE_BARRIER to_rt{};
        to_rt.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        to_rt.Transition = {res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET};
        list->ResourceBarrier(1, &to_rt);
        require_hr(list->Close(), "rb close");
        ID3D12CommandList* raw = list.Get();
        queue->ExecuteCommandLists(1, &raw);
        wait_queue(queue.Get());

        void* mapped{};
        D3D12_RANGE r{0, static_cast<SIZE_T>(total)};
        require_hr(rb->Map(0, &r, &mapped), "Map");
        std::vector<std::uint8_t> out(static_cast<std::size_t>(desc.Width) * desc.Height * 4);
        const auto* src_bytes = static_cast<const std::uint8_t*>(mapped);
        for (UINT y = 0; y < desc.Height; ++y) {
            std::memcpy(out.data() + static_cast<std::size_t>(y) * desc.Width * 4,
                        src_bytes + static_cast<std::size_t>(y) * fp.Footprint.RowPitch,
                        static_cast<std::size_t>(desc.Width) * 4);
        }
        D3D12_RANGE w_range{0, 0};
        rb->Unmap(0, &w_range);
        return out;
    }

    void require_no_debug_errors() {
        ComPtr<ID3D12InfoQueue> iq;
        if (FAILED(device.As(&iq))) return;
        const UINT64 count = iq->GetNumStoredMessages();
        for (UINT64 i = 0; i < count; ++i) {
            SIZE_T len{};
            iq->GetMessage(i, nullptr, &len);
            std::vector<std::byte> buf(len);
            auto* m = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
            require_hr(iq->GetMessage(i, m, &len), "GetMessage");
            if (m->Severity == D3D12_MESSAGE_SEVERITY_ERROR ||
                m->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION) {
                throw std::runtime_error(std::string("D3D12 validation error: ") + m->pDescription);
            }
        }
    }
};

xrfg::D3D12ReprojectionView make_view(UINT w, UINT h, UINT slice) {
    xrfg::D3D12ReprojectionView v{};
    v.pose.orientation = {0.F, 0.F, 0.F, 1.F};
    v.fov = {-0.75F, 0.75F, 0.75F, -0.75F};
    v.image_rect = {0, 0, w, h};
    v.array_slice = slice;
    return v;
}

void test_inproc_gpu(const std::filesystem::path& airframe_dir) {
    ScopedAirFrameIni ini(airframe_dir);
    SetEnvironmentVariableW(L"OFXR_RIFE_OUT_OF_PROCESS", nullptr);

    GpuFixture gpu;
    constexpr UINT kW = 1920, kH = 1600;
    auto a = gpu.create_tex(kW, kH, 2);
    auto b = gpu.create_tex(kW, kH, 2);
    gpu.fill_pattern(a.Get(), 0, 0);
    gpu.fill_pattern(b.Get(), 28, 0);
    std::array<ComPtr<ID3D12Resource>, 3> out_wait, out_queued;
    for (int i = 0; i < 3; ++i) {
        out_wait[i] = gpu.create_tex(kW, kH, 2);
        out_queued[i] = gpu.create_tex(kW, kH, 2);
    }
    const std::array<xrfg::D3D12ReprojectionView, 2> views{make_view(kW, kH, 0), make_view(kW, kH, 1)};
    const std::array<std::array<float, 4>, 2> id_rot{{{0, 0, 0, 1}, {0, 0, 0, 1}}};

    std::vector<std::uint8_t> expected_mid;
    // 1. Verify in-process generation, status/memory reporting, and exact parity
    //    between Completion::wait and Completion::queue_ordered across 2X/3X/4X.
    {
        xrfg::D3D12Rife rife;
        const HRESULT hr = rife.initialize(gpu.device.Get(), gpu.queue.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, 3, 0.35F);
        if (hr == E_NOTIMPL) {
            std::cout << "SKIP: NVIDIA GPU below SM 8.6\n";
            return;
        }
        require_hr(hr, "inproc D3D12Rife::initialize");

        require_hr(rife.generate(
            a.Get(), b.Get(), out_wait[0].Get(), views, views, views,
            id_rot, id_rot, D3D12_RESOURCE_STATE_RENDER_TARGET, 0.5F, {},
            xrfg::D3D12Rife::Completion::wait), "inproc generate wait");
        expected_mid = gpu.readback(out_wait[0].Get());

        const auto st = xrfg::rife_execution_status();
        require(st.active && st.airframe && !st.optimizing && !st.tensorrt && !st.vulkan && st.error == 0,
                "inproc rife_execution_status mismatch");
        const auto mem = xrfg::rife_memory_for_adapter(gpu.luid, false);
        require(mem.active && mem.valid && mem.process_id == GetCurrentProcessId() && mem.private_bytes > 0,
                "inproc rife_memory_for_adapter mismatch");

        for (unsigned factor : {2U, 3U, 4U}) {
            std::array<std::array<std::array<float, 4>, 2>, 3> ar{}, br{};
            for (unsigned i = 0; i < factor - 1; ++i) {
                const float ang = 0.012F * (i + 1) / factor;
                for (unsigned eye = 0; eye < 2; ++eye) {
                    ar[i][eye] = {0, std::sin(ang), 0, std::cos(ang)};
                    br[i][eye] = {0, -std::sin(ang * 0.7F), 0, std::cos(ang * 0.7F)};
                }
            }
            for (unsigned i = 0; i < factor - 1; ++i) {
                require_hr(rife.generate(
                    a.Get(), b.Get(), out_wait[i].Get(), views, views, views,
                    ar[i], br[i], D3D12_RESOURCE_STATE_RENDER_TARGET,
                    static_cast<float>(i + 1) / factor, {},
                    xrfg::D3D12Rife::Completion::wait), "seq wait");
            }
            std::array<xrfg::D3D12Rife::Output, 3> batch_out{};
            for (unsigned i = 0; i < factor - 1; ++i) {
                batch_out[i] = {out_queued[i].Get(), views, ar[i], br[i],
                                static_cast<float>(i + 1) / factor, {}};
            }
            require_hr(rife.generate_batch(
                a.Get(), b.Get(), views, views, {batch_out.data(), factor - 1},
                D3D12_RESOURCE_STATE_RENDER_TARGET,
                xrfg::D3D12Rife::Completion::queue_ordered), "batch queue_ordered");
            gpu.wait_queue(gpu.queue.Get());

            for (unsigned i = 0; i < factor - 1; ++i) {
                const auto p_wait = gpu.readback(out_wait[i].Get());
                const auto p_batch = gpu.readback(out_queued[i].Get());
                require(p_wait == p_batch, "inproc wait vs batch queue_ordered pixels differed");
            }
            std::cout << "INPROC_BATCH_PARITY factor=" << factor << " PASS\n";
        }

        // Failure injection after a deferred queue_ordered compose must not
        // corrupt the preceding deferred output.
        require_hr(rife.generate(
            a.Get(), b.Get(), out_queued[0].Get(), views, views, views,
            id_rot, id_rot, D3D12_RESOURCE_STATE_RENDER_TARGET, 0.5F, {},
            xrfg::D3D12Rife::Completion::queue_ordered), "deferred before rejection");
        const HRESULT rejected = rife.generate(
            a.Get(), b.Get(), out_queued[1].Get(), views, views, views,
            id_rot, id_rot, D3D12_RESOURCE_STATE_RENDER_TARGET, 1.0F, {},
            xrfg::D3D12Rife::Completion::queue_ordered);
        require(FAILED(rejected), "invalid fraction 1.0 must be rejected");
    }
    require(!xrfg::rife_execution_status().active, "status must clear after engine destruction");
    const auto saved_after_destroy = gpu.readback(out_queued[0].Get());
    require(!saved_after_destroy.empty() && saved_after_destroy == expected_mid,
            "deferred output corrupted by subsequent rejection or destruction");
    gpu.require_no_debug_errors();
    std::cout << "INPROC_LIFETIME_AND_REJECTION PASS\n";

    // 2. Concurrent two-queue multi-eye test.
    {
        std::array<ComPtr<ID3D12CommandQueue>, 2> qs;
        std::array<std::unique_ptr<xrfg::D3D12Rife>, 2> gens;
        std::array<ComPtr<ID3D12Resource>, 2> in_a, in_b, out_e;
        std::array<std::array<xrfg::D3D12ReprojectionView, 1>, 2> single_views;
        const std::array<std::array<float, 4>, 1> one_rot{{{0, 0, 0, 1}}};
        for (int e = 0; e < 2; ++e) {
            D3D12_COMMAND_QUEUE_DESC qd{};
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            require_hr(gpu.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&qs[e])), "eye queue");
            in_a[e] = gpu.create_tex(kW, kH, 1);
            in_b[e] = gpu.create_tex(kW, kH, 1);
            out_e[e] = gpu.create_tex(kW, kH, 1);
            gpu.fill_pattern(in_a[e].Get(), 0, static_cast<UINT>(e));
            gpu.fill_pattern(in_b[e].Get(), 20, static_cast<UINT>(e));
            single_views[e][0] = make_view(kW, kH, 0);
            gens[e] = std::make_unique<xrfg::D3D12Rife>();
            require_hr(gens[e]->initialize(gpu.device.Get(), qs[e].Get(), DXGI_FORMAT_R8G8B8A8_UNORM, 3, 0.35F),
                       "eye init");
        }
        auto run_eye = [&](int e) {
            for (int iter = 0; iter < 5; ++iter) {
                require_hr(gens[e]->generate(
                    in_a[e].Get(), in_b[e].Get(), out_e[e].Get(),
                    single_views[e], single_views[e], single_views[e],
                    one_rot, one_rot, D3D12_RESOURCE_STATE_RENDER_TARGET, 0.5F, {},
                    xrfg::D3D12Rife::Completion::queue_ordered), "concurrent eye generate");
            }
            gpu.wait_queue(qs[e].Get());
        };
        auto f0 = std::async(std::launch::async, run_eye, 0);
        auto f1 = std::async(std::launch::async, run_eye, 1);
        f0.get();
        f1.get();
        gpu.require_no_debug_errors();
        std::cout << "INPROC_CONCURRENT_TWO_QUEUES PASS\n";
    }

    // 3. Optional A/B parity check against out-of-process worker.
    if (std::filesystem::is_regular_file(airframe_dir / L"ofxr_rife_cuda.exe")) {
        auto run_once = [&](bool out_of_process, ComPtr<ID3D12Resource>& out_tex) {
            SetEnvironmentVariableW(L"OFXR_RIFE_OUT_OF_PROCESS", out_of_process ? L"1" : nullptr);
            xrfg::D3D12Rife rife;
            require_hr(rife.initialize(gpu.device.Get(), gpu.queue.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, 3, 0.35F),
                       "parity init");
            require_hr(rife.generate(
                a.Get(), b.Get(), out_tex.Get(), views, views, views,
                id_rot, id_rot, D3D12_RESOURCE_STATE_RENDER_TARGET, 0.5F, {},
                xrfg::D3D12Rife::Completion::queue_ordered), "parity generate");
            gpu.wait_queue(gpu.queue.Get());
        };
        auto out_inproc = gpu.create_tex(kW, kH, 2);
        auto out_oop = gpu.create_tex(kW, kH, 2);
        run_once(false, out_inproc);
        run_once(true, out_oop);
        SetEnvironmentVariableW(L"OFXR_RIFE_OUT_OF_PROCESS", nullptr);
        require(gpu.readback(out_inproc.Get()) == gpu.readback(out_oop.Get()),
                "in-process vs out-of-process pixels differed");
        gpu.require_no_debug_errors();
        std::cout << "INPROC_VS_OUT_OF_PROCESS_EXACT_PARITY PASS\n";
    }
}

void bench_inproc_vs_oop(const std::filesystem::path& airframe_dir) {
    if (!std::filesystem::is_regular_file(airframe_dir / L"ofxr_rife_cuda.exe")) return;
    ScopedAirFrameIni ini(airframe_dir);
    GpuFixture gpu(false);  // Release timing without D3D12 debug layer overhead.
    constexpr UINT kW = 1920, kH = 1600;
    auto a = gpu.create_tex(kW, kH, 2);
    auto b = gpu.create_tex(kW, kH, 2);
    gpu.fill_pattern(a.Get(), 0, 0);
    gpu.fill_pattern(b.Get(), 28, 0);
    auto out_inproc = gpu.create_tex(kW, kH, 2);
    auto out_oop = gpu.create_tex(kW, kH, 2);
    const std::array<xrfg::D3D12ReprojectionView, 2> views{make_view(kW, kH, 0), make_view(kW, kH, 1)};
    const std::array<std::array<float, 4>, 2> id_rot{{{0, 0, 0, 1}, {0, 0, 0, 1}}};

    SetEnvironmentVariableW(L"OFXR_RIFE_OUT_OF_PROCESS", nullptr);
    xrfg::D3D12Rife rife_inproc;
    require_hr(rife_inproc.initialize(gpu.device.Get(), gpu.queue.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, 3, 0.35F),
               "bench inproc init");
    SetEnvironmentVariableW(L"OFXR_RIFE_OUT_OF_PROCESS", L"1");
    xrfg::D3D12Rife rife_oop;
    require_hr(rife_oop.initialize(gpu.device.Get(), gpu.queue.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, 3, 0.35F),
               "bench oop init");
    SetEnvironmentVariableW(L"OFXR_RIFE_OUT_OF_PROCESS", nullptr);

    // Warm up both paths so GPU clocks stabilize before ABBA measurement.
    for (int i = 0; i < 10; ++i) {
        require_hr(rife_inproc.generate(a.Get(), b.Get(), out_inproc.Get(), views, views, views,
            id_rot, id_rot, D3D12_RESOURCE_STATE_RENDER_TARGET, 0.5F, {},
            xrfg::D3D12Rife::Completion::queue_ordered), "warm inproc");
        gpu.wait_queue(gpu.queue.Get());
        require_hr(rife_oop.generate(a.Get(), b.Get(), out_oop.Get(), views, views, views,
            id_rot, id_rot, D3D12_RESOURCE_STATE_RENDER_TARGET, 0.5F, {},
            xrfg::D3D12Rife::Completion::queue_ordered), "warm oop");
        gpu.wait_queue(gpu.queue.Get());
    }
    std::array<std::vector<double>, 2> cpu_ms, e2e_ms;
    for (int round = 0; round < 60; ++round) {
        const int mode = (round / 2 + round % 2) % 2;  // ABBA
        auto& gen = mode == 0 ? rife_inproc : rife_oop;
        auto* out = mode == 0 ? out_inproc.Get() : out_oop.Get();
        const auto t0 = std::chrono::steady_clock::now();
        require_hr(gen.generate(a.Get(), b.Get(), out, views, views, views,
            id_rot, id_rot, D3D12_RESOURCE_STATE_RENDER_TARGET, 0.5F, {},
            xrfg::D3D12Rife::Completion::queue_ordered), "bench iter");
        const auto t1 = std::chrono::steady_clock::now();
        gpu.wait_queue(gpu.queue.Get());
        const auto t2 = std::chrono::steady_clock::now();
        cpu_ms[mode].push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
        e2e_ms[mode].push_back(std::chrono::duration<double, std::milli>(t2 - t0).count());
    }
    for (int mode = 0; mode < 2; ++mode) {
        std::sort(cpu_ms[mode].begin(), cpu_ms[mode].end());
        std::sort(e2e_ms[mode].begin(), e2e_ms[mode].end());
        const auto n = cpu_ms[mode].size();
        std::cout << std::fixed << std::setprecision(3)
                  << "ABBA_BENCH mode=" << (mode == 0 ? "in_process" : "out_of_process")
                  << " n=" << n
                  << " cpu_submit_median_ms=" << cpu_ms[mode][n / 2]
                  << " gpu_e2e_median_ms=" << e2e_ms[mode][n / 2] << "\n";
    }
}

#endif  // defined(_M_X64) || defined(__x86_64__)

}  // namespace

int main(int argc, char** argv) {
    try {
        test_pe_authenticode_verification();
#if defined(_M_X64) || defined(__x86_64__)
        if (argc >= 2 && std::string_view(argv[1]) == "--airframe-dir" && argc >= 3) {
            const auto dir = std::filesystem::u8path(argv[2]);
            test_real_airframe_dll_signing_parity(dir);
            test_inproc_gpu(dir);
            if (argc >= 4 && std::string_view(argv[3]) == "--bench") {
                bench_inproc_vs_oop(dir);
            }
        }
#else
        (void)argc;
        (void)argv;
#endif
        return 0;
    } catch (const std::exception& e) {
        if (std::string_view(e.what()) == "SKIP_NO_NVIDIA_ADAPTER") {
            std::cout << "SKIP: No NVIDIA adapter present\n";
            return 77;
        }
        std::cerr << "FAILED: " << e.what() << "\n";
        return 1;
    }
}
