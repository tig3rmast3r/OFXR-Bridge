// Persistent protocol 2 worker for AirFrameXR v2.0.0, ABI 1.
// Keep CUDA and the engine out of the game process. stdout is protocol only.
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
static void verify(const fs::path& path, const string& expected) {
    ifstream input(path, ios::binary | ios::ate);
    auto size = input.tellg();
    require(size > 0 && size <= 128 * 1024 * 1024, "Invalid AirFrameXR file");
    vector<unsigned char> data(static_cast<size_t>(size));
    require(bool(input.seekg(0).read(reinterpret_cast<char*>(data.data()), size)), "Cannot read asset");
    unsigned char hash[32];
    require(BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, data.data(), ULONG(data.size()), hash, 32) == 0,
            "Cannot hash asset");
    constexpr char digits[] = "0123456789abcdef";
    string actual;
    for (auto byte : hash) { actual += digits[byte >> 4]; actual += digits[byte & 15]; }
    require(actual == expected, "AirFrameXR v2.0.0 asset mismatch");
}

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
    fs::path weights;

    template<class T> void symbol(T& target, const char* name) {
        target = reinterpret_cast<T>(GetProcAddress(library, name));
        require(target != nullptr, name);
    }
    void open(const fs::path& root) {
        const auto dll = root / "airframexr_rife.dll";
        weights = root / "rife44.afxw";
        verify(dll, "bb187ba39d43615a1fc7e547534f3aa68928383c63bdf62f5037e3bb1d8f9eb9");
        verify(weights, "c844ab0f69a154abafa840bc7906c7084bb5299950a65aeb585b15742e78e18f");
        library = LoadLibraryExW(dll.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        require(library != nullptr, "Cannot load AirFrameXR");
        int (*abi)();
        symbol(abi, "afx_rife_abi");
        require(abi() == 1, "Unsupported AirFrameXR ABI");
        symbol(create, "afx_rife_create");
        symbol(destroy, "afx_rife_destroy");
        symbol(run, "afx_rife_run");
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
