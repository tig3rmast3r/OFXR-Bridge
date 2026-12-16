// Ported from wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass v0.10.3.3 (GPL-3.0).
// Original licensing is retained in licenses/. No OptiScaler runtime dependency.
// Own NR pass host; see NrHost.h. Runs FP8 and INT8 Model A passes directly
// via NvAPI CUDA-on-D3D12 without nvngx_dlssnr.dll.

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <vector>

#include "nr_nvapi_cu.h"
#include "NrHost.h"
#include "NrHostPlan.h"
#include "NrWeightUpload.h"

namespace NrHost {
namespace {
using Microsoft::WRL::ComPtr;
using namespace NrHostPlan;
namespace fs = std::filesystem;

constexpr unsigned kCreateModule = 0xad1a677d, kCreateFunction = 0xe2436e22, kLaunch = 0x24973538,
                   kMergedTexture = 0x329fe6e0, kIndependentDescriptor = 0x0ddac234;
constexpr unsigned kRing = 64;   // per-evaluation descriptor slots (evaluations in flight at most)
constexpr unsigned kPerEval = 4; // colour SRV, motion SRV, output SRV, output UAV
constexpr unsigned kStatic = 6;  // history SRV/UAV, netout SRV/UAV, inputcopy SRV/UAV

void (*g_log)(const char*) = nullptr;
std::atomic<void*> g_driverQuery = nullptr;

void Log(const std::string& line) {
    const std::string text = "NR host: " + line;
    if (g_log) g_log(text.c_str());
    else fprintf(stderr, "%s\n", text.c_str());
}

void Check(HRESULT r, const char* what) {
    if (FAILED(r)) {
        char b[16]{};
        snprintf(b, sizeof b, "%08x", unsigned(r));
        Fail(std::string(what) + " failed (D3D12 status 0x" + b + ")");
    }
}

void NvCheck(NvAPI_Status r, const std::string& what) {
    if (r != NVAPI_OK) Fail(what + " failed (NVAPI status " + std::to_string(int(r)) + ")");
}

std::wstring Env(const wchar_t* key) {
    wchar_t* buf = nullptr;
    size_t len = 0;
    if (_wdupenv_s(&buf, &len, key) != 0 || !buf) return {};
    std::wstring result(buf);
    free(buf);
    return result;
}

std::string Narrow(const std::wstring& w) {
    std::string s;
    for (wchar_t c : w) s.push_back(c < 128 ? char(c) : '?');
    return s;
}

DXGI_FORMAT TypedViewFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
    case DXGI_FORMAT_R16G16B16A16_TYPELESS: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_TYPELESS: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case DXGI_FORMAT_R16G16_TYPELESS:       return DXGI_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32G32_TYPELESS:       return DXGI_FORMAT_R32G32_FLOAT;
    case DXGI_FORMAT_R32_TYPELESS:          return DXGI_FORMAT_R32_FLOAT;
    case DXGI_FORMAT_R16_TYPELESS:          return DXGI_FORMAT_R16_FLOAT;
    case DXGI_FORMAT_R10G10B10A2_TYPELESS:  return DXGI_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R8G8B8A8_TYPELESS:     return DXGI_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_B8G8R8A8_TYPELESS:     return DXGI_FORMAT_B8G8R8A8_UNORM;
    default: return fmt;
    }
}

// ---- NvAPI ------------------------------------------------------------------
using Query = void*(__cdecl*)(unsigned);
struct Api {
    PFN_NvAPI_D3D12_CreateCuModule createModule = nullptr;
    PFN_NvAPI_D3D12_CreateCuFunction createFunction = nullptr;
    PFN_NvAPI_D3D12_LaunchCuKernelChain launch = nullptr;
    PFN_NvAPI_D3D12_GetCudaMergedTextureSamplerObject mergedTexture = nullptr;
    PFN_NvAPI_D3D12_GetCudaIndependentDescriptorObject independent = nullptr;
    PFN_NvAPI_D3D12_DestroyCuModule destroyModule = nullptr;
    PFN_NvAPI_D3D12_DestroyCuFunction destroyFunction = nullptr;
    Query query = nullptr;
};

Api& GetApi() {
    static Api api;
    if (api.query) return api;
    auto query = reinterpret_cast<Query>(g_driverQuery.load());
    std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> module(nullptr, &FreeLibrary);
    if (!query) {
        module.reset(LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32));
        if (!module) Fail("the system's nvapi64.dll is not available (no NVIDIA driver?)");
        query = reinterpret_cast<Query>(GetProcAddress(module.get(), "nvapi_QueryInterface"));
        if (!query) Fail("nvapi_QueryInterface is missing from nvapi64.dll");
    }
    const auto initialize = reinterpret_cast<PFN_NvAPI_Initialize>(query(0x0150e828));
    Api a;
    a.createModule = reinterpret_cast<PFN_NvAPI_D3D12_CreateCuModule>(query(kCreateModule));
    a.createFunction = reinterpret_cast<PFN_NvAPI_D3D12_CreateCuFunction>(query(kCreateFunction));
    a.launch = reinterpret_cast<PFN_NvAPI_D3D12_LaunchCuKernelChain>(query(kLaunch));
    a.mergedTexture = reinterpret_cast<PFN_NvAPI_D3D12_GetCudaMergedTextureSamplerObject>(query(kMergedTexture));
    a.independent = reinterpret_cast<PFN_NvAPI_D3D12_GetCudaIndependentDescriptorObject>(query(kIndependentDescriptor));
    a.destroyModule = reinterpret_cast<PFN_NvAPI_D3D12_DestroyCuModule>(query(0x41c65285));
    a.destroyFunction = reinterpret_cast<PFN_NvAPI_D3D12_DestroyCuFunction>(query(0xdf295ea6));
    if (!a.createModule || !a.createFunction || !a.launch || !a.mergedTexture || !a.independent ||
        !a.destroyModule || !a.destroyFunction)
        Fail("the NVIDIA driver lacks the CUDA-on-D3D12 entry points the host needs (update the driver)");
    if (!initialize || initialize() != NVAPI_OK) Fail("NvAPI_Initialize failed");
    module.release(); // Retained for the process lifetime.
    a.query = query;
    api = a;
    return api;
}

std::pair<unsigned, unsigned> Architecture(ID3D12Device* device) {
    Api& api = GetApi();
    const auto enumerate = reinterpret_cast<PFN_NvAPI_EnumPhysicalGPUs>(api.query(0xe5ac921f));
    const auto logical = reinterpret_cast<PFN_NvAPI_GetLogicalGPUFromPhysicalGPU>(api.query(0xadd604d1));
    const auto info = reinterpret_cast<PFN_NvAPI_GPU_GetLogicalGpuInfo>(api.query(0x842b066e));
    const auto arch = reinterpret_cast<PFN_NvAPI_GPU_GetArchInfo>(api.query(0xd8265d24));
    if (!enumerate || !logical || !info || !arch) Fail("the NvAPI architecture query is unavailable");
    const LUID selected = device->GetAdapterLuid();
    NvPhysicalGpuHandle handles[NVAPI_MAX_PHYSICAL_GPUS]{};
    NvU32 count = 0;
    NvCheck(enumerate(handles, &count), "NvAPI_EnumPhysicalGPUs");
    for (NvU32 i = 0; i < count && i < NVAPI_MAX_PHYSICAL_GPUS; ++i) {
        NvLogicalGpuHandle group = nullptr;
        LUID luid{};
        NV_LOGICAL_GPU_DATA data{};
        data.version = NV_LOGICAL_GPU_DATA_VER;
        data.pOSAdapterId = &luid;
        if (logical(handles[i], &group) != NVAPI_OK || info(group, &data) != NVAPI_OK ||
            luid.LowPart != selected.LowPart || luid.HighPart != selected.HighPart)
            continue;
        NV_GPU_ARCH_INFO a{};
        a.version = NV_GPU_ARCH_INFO_VER;
        NvCheck(arch(handles[i], &a), "NvAPI_GPU_GetArchInfo");
        return {unsigned(a.architecture), unsigned(a.implementation)};
    }
    Fail("no NVIDIA GPU has the D3D12 adapter's LUID");
}

bool IsAmpere(std::pair<unsigned, unsigned> a) {
    return a.first == NV_GPU_ARCHITECTURE_GA100 && a.second != NV_GPU_ARCH_IMPLEMENTATION_GA100;
}
bool IsAda(std::pair<unsigned, unsigned> a) { return a.first == NV_GPU_ARCHITECTURE_AD100; }
bool IsBlackwell2(std::pair<unsigned, unsigned> a) { return a.first == NV_GPU_ARCHITECTURE_GB200; }

struct PlanLaunch : LaunchFields {
    NVAPI_CU_KERNEL_LAUNCH_PARAMS dispatch{};
};
using Plan = ModelPlan<PlanLaunch>;

// ---- per-device objects -----------------------------------------------------
struct Records : RecordLayout {
    ComPtr<ID3D12Resource> buffer;
};
struct DeviceState {
    std::map<std::string, NVDX_ObjectHandle> modules;
    std::map<std::pair<std::string, std::string>, NVDX_ObjectHandle> functions;
    std::map<std::string, std::shared_ptr<Records>> records;
    std::vector<ComPtr<IUnknown>> retired;
};
std::mutex g_mutex;
std::map<ID3D12Device*, DeviceState>& Devices() {
    static auto* d = new std::map<ID3D12Device*, DeviceState>;
    return *d;
}

NVDX_ObjectHandle FunctionFor(ID3D12Device* device, const KernelChoice& c) {
    Api& api = GetApi();
    auto& d = Devices()[device];
    const fs::path path = c.folder / ModuleFile(c);
    const std::string key = path.string();
    if (const auto f = d.functions.find({key, c.entry}); f != d.functions.end()) return f->second;
    NVDX_ObjectHandle module = nullptr;
    if (const auto m = d.modules.find(key); m != d.modules.end()) module = m->second;
    else {
        const auto blob = ReadAll(path);
        NvCheck(api.createModule(device, blob.data(), NvU32(blob.size()), &module),
                "loading kernel module " + path.filename().string() + " (" + c.code + ")");
        d.modules[key] = module;
    }
    NVDX_ObjectHandle function = nullptr;
    NvCheck(api.createFunction(device, module, c.entry.c_str(), &function),
            "kernel " + c.entry + " in " + path.filename().string());
    d.functions[{key, c.entry}] = function;
    return function;
}

std::shared_ptr<Records> RecordsFor(ID3D12Device* device, const fs::path& folder,
                                    const std::string& prefix, unsigned set) {
    const std::string stem = prefix + std::to_string(set);
    const fs::path bin = folder / (stem + ".bin"), txt = folder / (stem + ".txt");
    auto& d = Devices()[device];
    if (const auto found = d.records.find(bin.string()); found != d.records.end()) return found->second;
    auto r = std::make_shared<Records>();
    const auto blob = ReadAll(bin);
    r->Read(txt, bin, blob);
    const uint64_t bytes = (r->blendAt + 512 + 4096 + 255) / 256 * 256;
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = 1;
    desc.DepthOrArraySize = 1;
    desc.MipLevels = 1;
    desc.SampleDesc.Count = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_DEFAULT;
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
          D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&r->buffer)), "record buffer");
    ComPtr<ID3D12Resource> upload;
    heap.Type = D3D12_HEAP_TYPE_UPLOAD;
    desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc,
          D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload)), "record upload buffer");
    void* mapped = nullptr;
    Check(upload->Map(0, nullptr, &mapped), "record upload map");
    memset(mapped, 0, size_t(bytes));
    memcpy(mapped, blob.data(), blob.size());
    memcpy(static_cast<unsigned char*>(mapped) + r->blendAt, &kBlendWeight, 2);
    upload->Unmap(0, nullptr);
    NrWeightUpload::Copy(device, r->buffer.Get(), upload.Get(), bytes, D3D12_RESOURCE_STATE_COMMON);
    d.records[bin.string()] = r;
    Log("records " + stem + " loaded (" + std::to_string(blob.size() >> 20) + " MB)");
    return r;
}

} // namespace

// ---- the host ---------------------------------------------------------------
struct Host::Impl : ArenaLayout {
    ComPtr<ID3D12Device> device;
    Options options;
    unsigned W = 0, H = 0, set = 0;
    Plan plan;
    Geometry geometry{1920, 1080};
    std::vector<PlanLaunch*> order;
    std::shared_ptr<Records> records;
    ComPtr<ID3D12Resource> prepared;
    std::map<int, uint64_t> preparedOffset, preparedBytes;
    std::map<int, NVDX_ObjectHandle> prepareFunctions;
    bool preparedDone = false;
    ComPtr<ID3D12Resource> arena, history, netout, inputcopy;
    ComPtr<ID3D12DescriptorHeap> views, samplers;
    UINT viewStride = 0, samplerStride = 0;
    uint64_t historyTex = 0, historySurf = 0, netoutTex = 0, netoutSurf = 0, inputcopyTex = 0, inputcopySurf = 0;
    unsigned long long evaluations = 0;
    uint32_t sinceReset = 0;
    bool historyValid = false;
    bool reportedMissingMotion = false;
    std::pair<unsigned, unsigned> arch{0, 0};
    std::string kindText;
    std::array<std::array<uint64_t, 3>, kRing> ringTexHandles{};
    std::array<uint64_t, kRing> ringSurfHandles{};

    D3D12_CPU_DESCRIPTOR_HANDLE ViewCpu(UINT i) const {
        auto h = views->GetCPUDescriptorHandleForHeapStart();
        h.ptr += SIZE_T(i) * viewStride;
        return h;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE SamplerCpu(UINT i) const {
        auto h = samplers->GetCPUDescriptorHandleForHeapStart();
        h.ptr += SIZE_T(i) * samplerStride;
        return h;
    }
    uint64_t TexHandle(UINT view, UINT sampler) {
        NVAPI_D3D12_GET_CUDA_MERGED_TEXTURE_SAMPLER_OBJECT_PARAMS p{};
        p.structSizeIn = sizeof p;
        p.pDevice = device.Get();
        p.texDesc = ViewCpu(view);
        p.smpDesc = SamplerCpu(sampler);
        NvCheck(GetApi().mergedTexture(&p), "NvAPI_D3D12_GetCudaMergedTextureSamplerObject");
        return p.textureHandle;
    }
    uint64_t SurfHandle(UINT view) {
        NVAPI_D3D12_GET_CUDA_INDEPENDENT_DESCRIPTOR_OBJECT_PARAMS p{};
        p.structSizeIn = sizeof p;
        p.pDevice = device.Get();
        p.type = NVAPI_D3D12_GET_CUDA_INDEPENDENT_DESCRIPTOR_OBJECT_SURFACE;
        p.desc = ViewCpu(view);
        NvCheck(GetApi().independent(&p), "NvAPI_D3D12_GetCudaIndependentDescriptorObject");
        return p.handle;
    }
    void Srv(ID3D12Resource* r, UINT at) {
        const auto d = r->GetDesc();
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        v.Format = TypedViewFormat(d.Format);
        v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Texture2D.MipLevels = 1;
        device->CreateShaderResourceView(r, &v, ViewCpu(at));
    }
    void Uav(ID3D12Resource* r, UINT at) {
        const auto d = r->GetDesc();
        D3D12_UNORDERED_ACCESS_VIEW_DESC v{};
        v.Format = TypedViewFormat(d.Format);
        v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        device->CreateUnorderedAccessView(r, nullptr, &v, ViewCpu(at));
    }
    ComPtr<ID3D12Resource> Texture(const char* what) {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = W;
        d.Height = H;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        ComPtr<ID3D12Resource> r;
        Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
              D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(&r)), what);
        return r;
    }
    void EnsureGradingTextures() {
        if (netout) return;
        auto network = Texture("network output texture");
        auto input = Texture("input copy texture");
        Srv(network.Get(), 2);
        Uav(network.Get(), 3);
        Srv(input.Get(), 4);
        Uav(input.Get(), 5);
        netoutTex = TexHandle(2, 0);
        netoutSurf = SurfHandle(3);
        inputcopyTex = TexHandle(4, 0);
        inputcopySurf = SurfHandle(5);
        netout = std::move(network);
        inputcopy = std::move(input);
    }
};

Host::Host(std::unique_ptr<Impl> i) : impl(std::move(i)) {}
Host::~Host() {
    if (!impl) return;
    try {
        if (impl->options.callerTracksGpuLifetime) return;
        std::lock_guard g(g_mutex);
        auto& d = Devices()[impl->device.Get()];
        for (IUnknown* o : {static_cast<IUnknown*>(impl->arena.Get()), static_cast<IUnknown*>(impl->history.Get()),
                            static_cast<IUnknown*>(impl->netout.Get()), static_cast<IUnknown*>(impl->inputcopy.Get()),
                            static_cast<IUnknown*>(impl->views.Get()), static_cast<IUnknown*>(impl->samplers.Get()),
                            static_cast<IUnknown*>(impl->prepared.Get())})
            if (o) d.retired.emplace_back(o);
    } catch (...) {
    }
}

std::unique_ptr<Host> Host::Create(ID3D12Device* device, const Options& options,
                                   unsigned width, unsigned height, unsigned set) {
    std::lock_guard g(g_mutex);
    auto i = std::make_unique<Impl>();
    i->device = device;
    i->options = options;
    i->W = width;
    i->H = height;
    i->set = set;
    if (width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        Fail("frame dimensions exceed D3D12's texture limit");
    if (width < 64 || height < 64)
        Fail("frame " + std::to_string(width) + "x" + std::to_string(height) + " is too small");
    if (set < 1 || set > 7)
        Fail("set " + std::to_string(set) + " does not exist");
    const std::string setName = options.recordsName + std::to_string(set);
    i->arch = Architecture(device);
    i->plan = ReadPlan<PlanLaunch>(options.plan);
    if (options.kernels.empty()) Fail("no kernel folders configured");

    Choices choices;
    std::map<int, const KernelChoice*> kernelOf;
    std::set<std::string> codes;
    for (const auto& [folder, code0] : options.kernels) {
        std::string code = code0.empty() ? options.code : code0;
        if (code.empty())
            code = IsAmpere(i->arch) ? "sm86" : IsAda(i->arch) ? "sm89" : IsBlackwell2(i->arch) ? "sm120" : "";
        if (code.empty()) {
            char b[16]{};
            snprintf(b, sizeof b, "%x", i->arch.first);
            Fail(std::string("this GPU (architecture 0x") + b + ") is not an RTX 30, 40 or 50 series GPU");
        }
        const bool fits = code == "sm86" ? (IsAmpere(i->arch) || IsAda(i->arch))
                        : code == "sm89" ? IsAda(i->arch)
                        : code == "sm120" ? IsBlackwell2(i->arch)
                        : false;
        if (!fits) {
            char b[16]{};
            snprintf(b, sizeof b, "%x", i->arch.first);
            Fail("the " + code + " kernels cannot run on this GPU (architecture 0x" + b + ")");
        }
        codes.insert(code);
        ReadFolder(folder, code, choices);
    }
    for (const auto& c : codes) i->kindText += (i->kindText.empty() ? "" : "+") + c;

    const std::string layout = options.layout == 3108 ? "3108" : "3109";
    for (auto& l : i->plan.launches) {
        if (l.layout != "any" && l.layout != layout) continue;
        i->order.push_back(&l);
        const auto found = choices.find(l.idx);
        if (found == choices.end())
            Fail("no kernel for launch " + std::to_string(l.idx) + " (" + l.name + ") in the kernel folders");
        const KernelChoice* pick = nullptr;
        for (const auto& c : found->second) {
            if (!c.params || c.params == l.params) {
                if (pick && pick->params == l.params) continue;
                pick = &c;
                if (c.params == l.params) break;
            }
        }
        if (!pick)
            Fail("launch " + std::to_string(l.idx) + ": no kernel takes the " + std::to_string(l.params) + "-byte parameter block");
        if (!pick->name.empty() && pick->name != l.name)
            Fail("launch " + std::to_string(l.idx) + ": the manifest names " + pick->name + ", the plan " + l.name + " (" + pick->where + ")");
        kernelOf[l.idx] = pick;
        l.dispatch.hFunction = FunctionFor(device, *pick);
        if (!pick->prepare.empty()) {
            KernelChoice prep = *pick;
            prep.entry = pick->prepare;
            i->prepareFunctions[l.idx] = FunctionFor(device, prep);
        }
    }
    std::sort(i->order.begin(), i->order.end(), [](const PlanLaunch* a, const PlanLaunch* b) { return a->idx < b->idx; });

    i->records = RecordsFor(device, options.records, options.recordsName, set);
    for (const auto* l : i->order) {
        for (const auto& f : l->fields) {
            if (f.code == Code::Record) {
                const auto r = i->records->offsets.find(l->idx);
                if (r == i->records->offsets.end())
                    Fail(setName + ".txt has no record for launch " + std::to_string(l->idx));
                if (r->second.second != l->name)
                    Fail(setName + ".txt launch " + std::to_string(l->idx) + " is " + r->second.second + ", the plan's is " + l->name);
            }
        }
    }
    {
        uint64_t total = 0;
        for (const auto& [idx, function] : i->prepareFunctions) {
            (void)function;
            const auto bytes = i->records->bytes.find(idx);
            if (bytes == i->records->bytes.end() || !bytes->second)
                Fail("launch " + std::to_string(idx) + " has a 'prepare' but no record bytes in " + setName + ".txt");
            const uint64_t out = (uint64_t(double(bytes->second) * kernelOf.at(idx)->prepareFactor) + 255) / 256 * 256;
            i->preparedOffset[idx] = total;
            i->preparedBytes[idx] = out;
            total += out;
        }
        if (total) {
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            d.Width = total;
            d.Height = 1;
            d.DepthOrArraySize = 1;
            d.MipLevels = 1;
            d.SampleDesc.Count = 1;
            d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            D3D12_HEAP_PROPERTIES heap{};
            heap.Type = D3D12_HEAP_TYPE_DEFAULT;
            Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
                  D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&i->prepared)), "prepared record buffer");
            Log("prepared records: " + std::to_string(i->prepareFunctions.size()) + " launches, " + std::to_string(total >> 20) + " MB");
        }
    }

    Geometry& geo = i->geometry;
    geo = Geometry(width, height);
    i->Build(geo, i->plan, i->order);

    for (auto* l : i->order) {
        const KernelChoice base{};
        const auto it = kernelOf.find(l->idx);
        const auto& kernel = it == kernelOf.end() ? base : *it->second;
        const auto [grid, block] = Grid(l->name, geo, l->sx, l->sy);
        auto& dispatch = l->dispatch;
        dispatch.gridDim = {Apply(kernel.grid[0], grid.x), Apply(kernel.grid[1], grid.y), Apply(kernel.grid[2], grid.z)};
        dispatch.blockDim = {Apply(kernel.block[0], block.x), Apply(kernel.block[1], block.y), Apply(kernel.block[2], block.z)};
        dispatch.dynSharedMemBytes = kernel.shared;
        dispatch.paramSize = l->params;
    }

    {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = i->arenaBytes;
        d.Height = 1;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        Check(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &d,
              D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&i->arena)), "arena buffer");
    }
    i->history = i->Texture("history texture");
    {
        D3D12_DESCRIPTOR_HEAP_DESC h{};
        h.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        h.NumDescriptors = kStatic + kRing * kPerEval;
        h.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        Check(device->CreateDescriptorHeap(&h, IID_PPV_ARGS(&i->views)), "descriptor heap");
        h.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
        h.NumDescriptors = 2;
        Check(device->CreateDescriptorHeap(&h, IID_PPV_ARGS(&i->samplers)), "sampler heap");
        i->viewStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        i->samplerStride = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
        for (UINT k = 0; k < 2; ++k) {
            D3D12_SAMPLER_DESC s{};
            s.Filter = k == 0 ? D3D12_FILTER_MIN_MAG_MIP_POINT : D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            s.MaxAnisotropy = 1;
            s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
            s.MaxLOD = D3D12_FLOAT32_MAX;
            device->CreateSampler(&s, i->SamplerCpu(k));
        }
        i->Srv(i->history.Get(), 0);
        i->Uav(i->history.Get(), 1);
        const bool historyLinear = Env(L"NR_HOST_HISTORY_SAMPLER") != L"point";
        i->historyTex = i->TexHandle(0, historyLinear ? 1 : 0);
        i->historySurf = i->SurfHandle(1);
    }

    const uint64_t arena = i->arena->GetGPUVirtualAddress();
    const uint64_t recordBase = i->records ? i->records->buffer->GetGPUVirtualAddress() : 0;
    const uint64_t preparedBase = i->prepared ? i->prepared->GetGPUVirtualAddress() : 0;
    for (auto* l : i->order) {
        uint64_t record = 0;
        if (i->preparedOffset.contains(l->idx)) record = preparedBase + i->preparedOffset.at(l->idx);
        else if (i->records->offsets.contains(l->idx)) record = recordBase + i->records->offsets.at(l->idx).first;
        BindParameters(*l, geo, *i, arena, record, recordBase + i->records->blendAt);
    }

    Log("pass host ready: " + std::to_string(width) + "x" + std::to_string(height) + ", " + setName +
        ", kernels " + i->kindText + ", " + std::to_string(i->order.size()) + " launches, arena " +
        std::to_string(i->arenaBytes >> 20) + " MB (flags " + std::to_string(i->flagBytes) + " B), layout " + layout);
    return std::unique_ptr<Host>(new Host(std::move(i)));
}

void Host::Evaluate(ID3D12GraphicsCommandList* commands, ID3D12Resource* colour, ID3D12Resource* motion,
                    ID3D12Resource* output, const Settings& s, bool reset) {
    Impl& m = *impl;
    if (!colour || !output) Fail("no colour or output resource");
    const auto cd = colour->GetDesc(), od = output->GetDesc();
    if (cd.Width != m.W || cd.Height != m.H || od.Width != m.W || od.Height != m.H)
        Fail("the colour/output size differs from the host's " + std::to_string(m.W) + "x" + std::to_string(m.H));
    if (s.style > 2) Fail("style " + std::to_string(s.style));
    const bool resetFrame = reset || !m.historyValid || !motion;
    if (motion) m.reportedMissingMotion = false;
    else if (!reset && !m.reportedMissingMotion) {
        Log("motion vectors unavailable, resetting history until they return");
        m.reportedMissingMotion = true;
    }

    const bool graded = s.style != 0 || s.intensity != 1.f;
    if (graded) m.EnsureGradingTextures();
    const unsigned slot = unsigned(m.evaluations % kRing);
    const UINT base = kStatic + slot * kPerEval;
    m.Srv(colour, base + 0);
    if (!resetFrame) m.Srv(motion, base + 1);
    if (!graded) m.Srv(output, base + 2);
    m.Uav(output, base + 3);
    if (!m.ringTexHandles[slot][0]) m.ringTexHandles[slot][0] = m.TexHandle(base + 0, 0);
    if (!resetFrame && !m.ringTexHandles[slot][1]) m.ringTexHandles[slot][1] = m.TexHandle(base + 1, 0);
    if (!graded && !m.ringTexHandles[slot][2]) m.ringTexHandles[slot][2] = m.TexHandle(base + 2, 0);
    if (!m.ringSurfHandles[slot]) m.ringSurfHandles[slot] = m.SurfHandle(base + 3);

    const uint64_t colourTex = m.ringTexHandles[slot][0];
    const uint64_t motionTex = motion && !resetFrame ? m.ringTexHandles[slot][1] : 0;
    const uint64_t outputTex = graded ? 0 : m.ringTexHandles[slot][2];
    const uint64_t outputSurf = m.ringSurfHandles[slot];

    ID3D12DescriptorHeap* heaps[] = {m.views.Get(), m.samplers.Get()};
    commands->SetDescriptorHeaps(2, heaps);

    const uint64_t recordBase = m.records ? m.records->buffer->GetGPUVirtualAddress() : 0;
    const Geometry& geo = m.geometry;
    const FrameHandles handles{colourTex, motionTex, outputTex, outputSurf, m.historyTex, m.historySurf,
                               m.netoutTex, m.netoutSurf, m.inputcopyTex, m.inputcopySurf};
    const auto launch = GetApi().launch;
    const uint64_t preparedBase = m.prepared ? m.prepared->GetGPUVirtualAddress() : 0;
    if (m.prepared && !m.preparedDone) {
        struct PrepareParams { uint64_t in, out; uint32_t inBytes, outBytes; int32_t launch, pad; };
        std::vector<PrepareParams> prepArgs;
        std::vector<NVAPI_CU_KERNEL_LAUNCH_PARAMS> prepBatch;
        prepArgs.reserve(m.prepareFunctions.size());
        prepBatch.reserve(m.prepareFunctions.size());
        for (const auto& [idx, function] : m.prepareFunctions) {
            PrepareParams pp{};
            pp.in = recordBase + m.records->offsets.at(idx).first;
            pp.out = preparedBase + m.preparedOffset.at(idx);
            pp.inBytes = uint32_t(m.records->bytes.at(idx));
            pp.outBytes = uint32_t(m.preparedBytes.at(idx));
            pp.launch = idx;
            prepArgs.push_back(pp);
            NVAPI_CU_KERNEL_LAUNCH_PARAMS p{};
            p.hFunction = function;
            p.gridDim = {std::max(1u, std::min(1024u, (pp.outBytes + 1023) / 1024)), 1, 1};
            p.blockDim = {256, 1, 1};
            p.paramSize = sizeof pp;
            prepBatch.push_back(p);
        }
        for (size_t k = 0; k < prepBatch.size(); ++k) {
            prepBatch[k].pParams = &prepArgs[k];
            const auto status = launch(commands, &prepBatch[k], 1);
            if (status != NVAPI_OK) NvCheck(status, "preparing weight records");
        }
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        commands->ResourceBarrier(1, &b);
        m.preparedDone = true;
    }

    // NOTE: Always call NvAPI_D3D12_LaunchCuKernelChain with numKernels == 1 (matching nvngx_dlssnr.dll).
    for (PlanLaunch* l : m.order) {
        if (l->gradedOnly && !graded) continue;
        const bool skipRedundantBarrier = !m.options.barriersAll && (l->idx == 1 || l->idx == 156);
        const bool barrier = m.options.barriersAll || (l->barrier && !skipRedundantBarrier);
        if (barrier) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
            b.UAV.pResource = nullptr;
            commands->ResourceBarrier(1, &b);
        }
        if (!l->dynamicFields.empty())
            FrameParameters(*l, geo, m.plan.grades, s, handles, resetFrame, graded, m.sinceReset);
        auto& block = l->parameters;
        auto p = l->dispatch;
        p.pParams = block.data();
        const auto status = launch(commands, &p, 1);
        if (status != NVAPI_OK) NvCheck(status, "launch " + std::to_string(l->idx) + " (" + l->name + ")");
    }

    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    commands->ResourceBarrier(1, &b);
    m.historyValid = true;
    m.sinceReset = resetFrame ? 1u : m.sinceReset + 1u;
    ++m.evaluations;
}

unsigned Host::Width() const { return impl->W; }
unsigned Host::Height() const { return impl->H; }
unsigned Host::Set() const { return impl->set; }
unsigned long long Host::Evaluations() const { return impl->evaluations; }
std::string Host::Status() const {
    return "own pass host: " + impl->kindText + ", " + impl->options.recordsName + std::to_string(impl->set) + ", " +
           std::to_string(impl->W) + "x" + std::to_string(impl->H) + ", " +
           std::to_string(impl->evaluations) + " evaluations";
}

Options Int8Options(const fs::path& folder) {
    Options o;
    o.enabled = true;
    o.plan = folder / "modelA_i8.plan";
    o.records = folder;
    o.recordsName = "int8_set";
    o.kernels.push_back({folder, std::string()});
    o.code = Narrow(Env(L"NR_HOST_CODE"));
    if (!o.code.empty() && o.code != "sm86" && o.code != "sm89" && o.code != "sm120")
        Fail("NR_HOST_CODE must be sm86, sm89 or sm120 for the INT8 models");
    o.barriersAll = Env(L"NR_HOST_BARRIERS") == L"all";
    o.callerTracksGpuLifetime = true;
    return o;
}

Options Fp8Options(const fs::path& folder) {
    Options o;
    o.enabled = true;
    o.plan = folder / "modelA_fp8.plan";
    o.records = folder;
    o.recordsName = "fp8_set";
    o.kernels.push_back({folder, std::string()});
    o.code = Narrow(Env(L"NR_HOST_CODE"));
    if (!o.code.empty() && o.code != "sm86" && o.code != "sm89" && o.code != "sm120")
        Fail("NR_HOST_CODE must be sm86, sm89 or sm120 for the FP8 models");
    o.barriersAll = Env(L"NR_HOST_BARRIERS") == L"all";
    o.callerTracksGpuLifetime = true;
    return o;
}

void ReleaseDevice(ID3D12Device* device) {
    NrWeightUpload::Collect();
    std::lock_guard g(g_mutex);
    auto& devices = Devices();
    const auto found = devices.find(device);
    if (found == devices.end()) return;
    auto& state = found->second;
    if (!state.modules.empty()) {
        auto& api = GetApi();
        for (const auto& [key, function] : state.functions) {
            (void)key;
            api.destroyFunction(device, function);
        }
        for (const auto& [path, module] : state.modules) {
            (void)path;
            api.destroyModule(device, module);
        }
    }
    devices.erase(found);
}

void SetLog(void (*log)(const char* line)) { g_log = log; }
void SetDriverQuery(void* query) { g_driverQuery = query; }

} // namespace NrHost
