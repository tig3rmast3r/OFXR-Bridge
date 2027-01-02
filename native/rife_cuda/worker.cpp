// Persistent protocol 2 worker for AirFrameXR v2.0.6 (revised FP16, sm_86+)
// and v2.0.7 (FP8, sm_89/sm_120), ABI 1. Used by 32-bit x86 layers or when
// OFXR_RIFE_OUT_OF_PROCESS=1 is set. stdout is protocol only.
#include <windows.h>
#include <bcrypt.h>
#include <cuda.h>
#include "json.hpp"
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using Json = nlohmann::json;
using namespace std;
namespace fs = std::filesystem;

static void require(bool ok, const char* message) {
    if (!ok) throw runtime_error(message);
}
static void check(CUresult status) {
    if (status != CUDA_SUCCESS) {
        const char* description = nullptr;
        cuGetErrorString(status, &description);
        throw runtime_error(description ? description : "CUDA driver error");
    }
}
static string hash_ranges(const vector<unsigned char>& data,
                          const vector<pair<size_t, size_t>>& ranges) {
    BCRYPT_ALG_HANDLE alg{};
    BCRYPT_HASH_HANDLE hash{};
    require(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0,
            "Cannot open SHA256 provider");
    struct Guard {
        BCRYPT_ALG_HANDLE& a; BCRYPT_HASH_HANDLE& h;
        ~Guard() { if (h) BCryptDestroyHash(h); if (a) BCryptCloseAlgorithmProvider(a, 0); }
    } guard{alg, hash};
    require(BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0, "Cannot create hash");
    for (auto [offset, len] : ranges) {
        if (len == 0) continue;
        require(BCryptHashData(hash, const_cast<PUCHAR>(data.data() + offset), ULONG(len), 0) == 0,
                "Cannot hash asset");
    }
    unsigned char digest[32];
    require(BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0, "Cannot finish hash");
    constexpr char digits[] = "0123456789abcdef";
    string actual;
    for (auto byte : digest) { actual += digits[byte >> 4]; actual += digits[byte & 15]; }
    return actual;
}
static vector<unsigned char> read_asset(const fs::path& path) {
    ifstream input(path, ios::binary | ios::ate);
    auto size = input.tellg();
    require(size > 0 && size <= 128 * 1024 * 1024, "Invalid AirFrameXR file");
    vector<unsigned char> data(static_cast<size_t>(size));
    require(bool(input.seekg(0).read(reinterpret_cast<char*>(data.data()), size)), "Cannot read asset");
    return data;
}
static void verify(const fs::path& path, const string& expected) {
    auto data = read_asset(path);
    require(hash_ranges(data, {{0, data.size()}}) == expected, "AirFrameXR v2.0.0 asset mismatch");
}
static void verify_pe_dll(const fs::path& path, const string& expected_raw, const string& expected_auth) {
    auto data = read_asset(path);
    require(data.size() >= 0x40 && data[0] == 'M' && data[1] == 'Z', "Invalid AirFrameXR PE");
    uint32_t pe{}; memcpy(&pe, data.data() + 0x3C, 4);
    require(size_t(pe) + 24 + 112 + 40 <= data.size(), "Truncated AirFrameXR PE");
    uint32_t sig{}; memcpy(&sig, data.data() + pe, 4);
    uint16_t magic{}; memcpy(&magic, data.data() + pe + 24, 2);
    require(sig == 0x00004550U && magic == 0x20BU, "Invalid AirFrameXR PE32+");
    const size_t chk_off = size_t(pe) + 24 + 64;
    const size_t sec_dir_off = size_t(pe) + 24 + 112 + 32;
    uint32_t sec_va{}, sec_sz{};
    memcpy(&sec_va, data.data() + sec_dir_off, 4);
    memcpy(&sec_sz, data.data() + sec_dir_off + 4, 4);
    size_t end = data.size();
    if (sec_sz != 0) {
        require(sec_va >= sec_dir_off + 8 && size_t(sec_va) + sec_sz == data.size(),
                "Invalid AirFrameXR security directory");
        end = sec_va;
    } else {
        require(sec_va == 0, "Invalid AirFrameXR security directory");
    }
    const string auth = hash_ranges(data, {
        {0, chk_off},
        {chk_off + 4, sec_dir_off - (chk_off + 4)},
        {sec_dir_off + 8, end - (sec_dir_off + 8)},
    });
    require(auth == expected_auth, "AirFrameXR v2.0.0 PE digest mismatch");
    if (sec_sz == 0) {
        require(hash_ranges(data, {{0, data.size()}}) == expected_raw, "AirFrameXR v2.0.0 asset mismatch");
    }
}

static constexpr const char* kFp16DllRaw = "c62beb8e4cfc02e6d337a49dcaf27910b1aadcb32fe57beaa0842bdd66bfe6f8";
static constexpr const char* kFp16DllAuth = "b3c323f923fa3a45c3dcbdfde8e4f54041e5562129e3b9cc7608b9374aea2840";
static constexpr const char* kFp16Weights = "c844ab0f69a154abafa840bc7906c7084bb5299950a65aeb585b15742e78e18f";
static constexpr const char* kFp8DllRaw = "301049753844b56edd29168ab683ef771618e8f320609133c4e848e7d1b2c0e8";
static constexpr const char* kFp8DllAuth = "e0c22eed7484a058c518e006b85d15d1b4cc5cff7aa8c0641207447d8b135492";
static constexpr const char* kFp8Weights = "b38fe9bcbc4620c77b8ae235d5c6877fad26fa6a5ff6de746780ac2ab38ec48f";

struct Engine {
    HMODULE library{};
    void* (*create)(const wchar_t*, int, int, int, char*, int){};
    void (*destroy)(void*){};
    int (*run)(void*, CUdeviceptr, CUdeviceptr, float*, CUdeviceptr, CUdeviceptr, CUstream, char*, int){};
    CUmodule module{};
    CUfunction expand{}, combine{};
    CUcontext context{};
    CUdevice device{};
    CUstream stream{};
    uint64_t luid{};
    fs::path root_dir;
    fs::path weights;
    bool using_fp8{};

    template<class T> void symbol(T& target, const char* name) {
        target = reinterpret_cast<T>(GetProcAddress(library, name));
        require(target != nullptr, name);
    }
    void load_pair(bool fp8) {
        const auto dll = fp8 ? (root_dir / "fp8" / "airframexr_rife.dll") : (root_dir / "airframexr_rife.dll");
        const auto wgt = fp8 ? (root_dir / "fp8" / "rife44.afxw") : (root_dir / "rife44.afxw");
        verify_pe_dll(dll, fp8 ? kFp8DllRaw : kFp16DllRaw, fp8 ? kFp8DllAuth : kFp16DllAuth);
        verify(wgt, fp8 ? kFp8Weights : kFp16Weights);
        HMODULE next = LoadLibraryExW(dll.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        require(next != nullptr, "Cannot load AirFrameXR");
        if (library) FreeLibrary(library);
        library = next;
        weights = wgt;
        using_fp8 = fp8;
        int (*abi)();
        symbol(abi, "afx_rife_abi");
        require(abi() == 1, "Unsupported AirFrameXR ABI");
        symbol(create, "afx_rife_create");
        symbol(destroy, "afx_rife_destroy");
        symbol(run, "afx_rife_run");
    }
    void open(const fs::path& root) {
        root_dir = root;
        // Verify the baseline 2.0.6 FP16 pair up front so corrupt packages fail fast.
        verify_pe_dll(root_dir / "airframexr_rife.dll", kFp16DllRaw, kFp16DllAuth);
        verify(root_dir / "rife44.afxw", kFp16Weights);
        check(cuInit(0));
    }
    void select(uint64_t requested) {
        if (context) { require(requested == luid, "Adapter changed"); return; }
        int count{};
        check(cuDeviceGetCount(&count));
        for (int i = 0; i < count; ++i) {
            uint64_t identity{};
            unsigned mask{};
            check(cuDeviceGet(&device, i));
            if (cuDeviceGetLuid(reinterpret_cast<char*>(&identity), &mask, device) != CUDA_SUCCESS ||
                requested != identity) continue;
            int major{}, minor{};
            check(cuDeviceGetAttribute(&major, CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MAJOR, device));
            check(cuDeviceGetAttribute(&minor, CU_DEVICE_ATTRIBUTE_COMPUTE_CAPABILITY_MINOR, device));
            require(major * 10 + minor >= 86, "AirFrameXR requires SM 8.6 or newer");
            wchar_t force_env[16]{};
            const bool force_fp16 = GetEnvironmentVariableW(L"OFXR_RIFE_FORCE_FP16", force_env, 16) > 0 && force_env[0] == L'1';
            const bool fp8_gpu = (major == 8 && minor == 9) || (major == 12 && minor == 0);
            const bool fp8_present = fs::is_regular_file(root_dir / "fp8" / "airframexr_rife.dll") &&
                                     fs::is_regular_file(root_dir / "fp8" / "rife44.afxw");
            if (fp8_gpu && fp8_present && !force_fp16) {
                try { load_pair(true); } catch (...) { load_pair(false); }
            } else {
                load_pair(false);
            }
            luid = requested;
            check(cuDevicePrimaryCtxRetain(&context, device));
            check(cuCtxSetCurrent(context));
            check(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING));
            check(cuModuleLoad(&module, "planes.ptx"));
            check(cuModuleGetFunction(&expand, module, "expand"));
            check(cuModuleGetFunction(&combine, module, "combine"));
            return;
        }
        throw runtime_error("No CUDA adapter matches the D3D12 LUID");
    }
    ~Engine() {
        if (stream) cuStreamSynchronize(stream);
        if (module) cuModuleUnload(module);
        if (stream) cuStreamDestroy(stream);
        if (library) FreeLibrary(library);
        if (context) cuDevicePrimaryCtxRelease(device);
    }
};

struct Buffer {
    CUexternalMemory memory{};
    CUdeviceptr ptr{};
    void attach(const Json& desc, size_t bytes) {
        CUDA_EXTERNAL_MEMORY_HANDLE_DESC shared{};
        shared.type = CU_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE;
        shared.flags = CUDA_EXTERNAL_MEMORY_DEDICATED;
        shared.handle.win32.handle = reinterpret_cast<HANDLE>(desc.at(0).get<uintptr_t>());
        shared.size = desc.at(1).get<uint64_t>();
        auto status = cuImportExternalMemory(&memory, &shared);
        CloseHandle(shared.handle.win32.handle);
        check(status);
        CUDA_EXTERNAL_MEMORY_BUFFER_DESC mapping{};
        mapping.size = bytes;
        check(cuExternalMemoryGetMappedBuffer(&ptr, memory, &mapping));
    }
    ~Buffer() {
        if (ptr) cuMemFree(ptr);
        if (memory) cuDestroyExternalMemory(memory);
    }
};

// All fractional banks with the same shape share scratch and one inference
// context. FIFO stream ordering protects each bank until its output is stored.
struct Graph {
    Engine& gpu;
    void* handle{};
    int w, h, eyes, pw, ph;
    CUdeviceptr a{}, b{}, flow{}, mask{};
    explicit Graph(Engine& engine) : gpu(engine) {}
    void prepare(int width, int height, int n) {
        w = width; h = height; eyes = n;
        pw = (w + 31) & ~31; ph = (h + 31) & ~31;
        const size_t bytes = size_t(pw) * ph * n * sizeof(float);
        check(cuMemAlloc(&a, bytes * 3));
        check(cuMemAlloc(&b, bytes * 3));
        check(cuMemAlloc(&flow, bytes * 4));
        check(cuMemAlloc(&mask, bytes));
        char error[512]{};
        handle = gpu.create(gpu.weights.c_str(), n, pw, ph, error, sizeof(error));
        if (!handle && gpu.using_fp8) {
            gpu.load_pair(false);
            error[0] = '\0';
            handle = gpu.create(gpu.weights.c_str(), n, pw, ph, error, sizeof(error));
        }
        require(handle != nullptr, error);
    }
    void infer(Buffer* buffers, float fraction) {
        require(fraction >= .05f && fraction <= .95f, "Invalid fraction");
        for (int i = 0; i < 2; ++i) {
            void* args[]{&buffers[i].ptr, i ? &b : &a, &w, &h, &pw, &ph};
            check(cuLaunchKernel(gpu.expand, pw/16, ph/16, eyes*3, 16,16,1, 0, gpu.stream, args, nullptr));
        }
        float times[]{fraction, fraction};
        char error[512]{};
        require(gpu.run(handle, a, b, times, flow, mask, gpu.stream, error, sizeof(error)) == 0, error);
        void* args[]{&flow, &mask, &buffers[2].ptr, &w, &h, &pw, &ph};
        check(cuLaunchKernel(gpu.combine, pw/16, ph/16, eyes, 16,16,1, 0, gpu.stream, args, nullptr));
    }
    ~Graph() {
        cuStreamSynchronize(gpu.stream);
        if (handle) gpu.destroy(handle);
        for (auto p : {a,b,flow,mask}) if (p) cuMemFree(p);
    }
};

struct Bank {
    shared_ptr<Graph> graph;
    Buffer buffers[3];
};

int main() {
    try {
        Engine gpu;
        gpu.open(fs::current_path());
        map<uint64_t, Bank> banks;
        cout << R"({"ok":true,"protocol":2,"fraction_batch":true,"backend":"airframe"})" << endl;
        auto infer = [&](const Json& item) {
            auto& bank = banks.at(item.at("id").get<uint64_t>());
            require(item.at("model") == 3, "AirFrameXR needs RIFE 4.4");
            bank.graph->infer(bank.buffers, item.at("fraction").get<float>());
        };
        for (string line; getline(cin, line);) {
            const auto request = Json::parse(line);
            const auto op = request.at("op").get<string>();
            if (op == "shutdown") break;
            if (op == "configure") {
                gpu.select(request.at("luid").get<uint64_t>());
                int w = request.at("width"), h = request.at("height"), n = request.at("eyes");
                require(w > 0 && w <= 16384 && h > 0 && h <= 16384 && (n == 1 || n == 2), "Invalid shape");
                auto [it, added] = banks.try_emplace(request.at("id").get<uint64_t>());
                require(added, "Duplicate bank");
                auto& bank = it->second;
                for (auto& [id, other] : banks) {
                    auto& g = other.graph;
                    if (g && g->w == w && g->h == h && g->eyes == n) { bank.graph = g; break; }
                }
                if (!bank.graph) {
                    bank.graph = make_shared<Graph>(gpu);
                    bank.graph->prepare(w, h, n);
                }
                for (int i = 0; i < 3; ++i)
                    bank.buffers[i].attach(request.at("buffers").at(i), size_t(w)*h*n*(i == 2 ? 5 : 3)*2);
            } else if (op == "release") {
                banks.erase(request.at("id").get<uint64_t>());
            } else if (op == "infer" || op == "infer_batch") {
                try {
                    if (op == "infer") infer(request);
                    else for (auto& item : request.at("requests")) infer(item);
                    check(cuStreamSynchronize(gpu.stream));
                } catch (...) {
                    cuStreamSynchronize(gpu.stream);
                    throw;
                }
            } else require(op == "memory", "Unknown operation");
            cout << R"({"ok":true,"backend":"airframe"})" << endl;
        }
        return 0;
    } catch (const exception& error) {
        cout << Json{{"ok",false},{"error",error.what()}}.dump() << endl;
        return 1;
    }
}
