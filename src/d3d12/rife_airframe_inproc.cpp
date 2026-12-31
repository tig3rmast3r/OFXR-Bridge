#include "rife_airframe_inproc.hpp"

#include <bcrypt.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <vector>

namespace xrfg::rife_inproc {
namespace {

constexpr std::size_t kMaxAssetBytes = 128U * 1024U * 1024U;

bool read_file_bytes(const std::filesystem::path& path, std::vector<std::byte>& out) noexcept {
    try {
        std::ifstream input(path, std::ios::binary | std::ios::ate);
        if (!input) return false;
        const auto end = input.tellg();
        if (end <= 0 || static_cast<std::uint64_t>(end) > kMaxAssetBytes) return false;
        out.resize(static_cast<std::size_t>(end));
        input.seekg(0);
        return static_cast<bool>(
            input.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(out.size())));
    } catch (...) {
        return false;
    }
}

std::string bytes_to_hex(const unsigned char* hash, std::size_t length) {
    static constexpr char kDigits[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(length * 2);
    for (std::size_t i = 0; i < length; ++i) {
        hex.push_back(kDigits[hash[i] >> 4]);
        hex.push_back(kDigits[hash[i] & 0x0F]);
    }
    return hex;
}

template <class T>
bool read_le(std::span<const std::byte> data, std::size_t offset, T& value) noexcept {
    if (offset > data.size() || sizeof(T) > data.size() - offset) return false;
    std::memcpy(&value, data.data() + offset, sizeof(T));
    return true;
}

struct BCryptSha256 {
    BCRYPT_ALG_HANDLE alg{};
    BCRYPT_HASH_HANDLE hash{};
    bool ok{};

    BCryptSha256() noexcept {
        if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0) return;
        if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) != 0) {
            BCryptCloseAlgorithmProvider(alg, 0);
            alg = nullptr;
            return;
        }
        ok = true;
    }
    ~BCryptSha256() {
        if (hash) BCryptDestroyHash(hash);
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    }
    bool update(const std::byte* ptr, std::size_t len) noexcept {
        if (!ok) return false;
        if (len == 0) return true;
        return BCryptHashData(
                   hash,
                   reinterpret_cast<PUCHAR>(const_cast<std::byte*>(ptr)),
                   static_cast<ULONG>(len),
                   0) == 0;
    }
    bool finish(std::string& out_hex) noexcept {
        if (!ok) return false;
        unsigned char digest[32]{};
        if (BCryptFinishHash(hash, digest, sizeof(digest), 0) != 0) return false;
        try {
            out_hex = bytes_to_hex(digest, sizeof(digest));
            return true;
        } catch (...) {
            return false;
        }
    }
};

}  // namespace

bool sha256_hex(std::span<const std::byte> data, std::string& out_hex) noexcept {
    BCryptSha256 hasher;
    return hasher.update(data.data(), data.size()) && hasher.finish(out_hex);
}

bool pe_authenticode_sha256_hex(
    std::span<const std::byte> data,
    std::string& out_hex,
    bool* has_security_dir) noexcept {
    if (has_security_dir) *has_security_dir = false;
    if (data.size() < 0x40) return false;
    std::uint16_t mz{};
    std::uint32_t pe_offset{};
    if (!read_le(data, 0, mz) || mz != 0x5A4D) return false;
    if (!read_le(data, 0x3C, pe_offset)) return false;

    std::uint32_t pe_sig{};
    if (!read_le(data, pe_offset, pe_sig) || pe_sig != 0x00004550U) return false;

    const std::size_t opt_offset = static_cast<std::size_t>(pe_offset) + 24U;
    std::uint16_t magic{};
    if (!read_le(data, opt_offset, magic)) return false;
    // PE32 (0x10b) or PE32+ (0x20b).
    if (magic != 0x20BU && magic != 0x10BU) return false;

    const std::size_t checksum_offset = opt_offset + 64U;
    const std::size_t num_rva_offset = opt_offset + (magic == 0x20BU ? 108U : 92U);
    const std::size_t data_dir_offset = opt_offset + (magic == 0x20BU ? 112U : 96U);
    std::uint32_t num_rva{};
    if (!read_le(data, num_rva_offset, num_rva) || num_rva <= 4U) return false;

    // IMAGE_DIRECTORY_ENTRY_SECURITY is index 4 (8 bytes: file offset + size).
    const std::size_t sec_dir_offset = data_dir_offset + 4U * 8U;
    std::uint32_t sec_va{};
    std::uint32_t sec_size{};
    if (!read_le(data, sec_dir_offset, sec_va) || !read_le(data, sec_dir_offset + 4U, sec_size)) {
        return false;
    }

    std::size_t hash_end = data.size();
    if (sec_size != 0) {
        if (sec_va < sec_dir_offset + 8U || sec_va > data.size() ||
            sec_size > data.size() - sec_va ||
            static_cast<std::size_t>(sec_va) + sec_size != data.size()) {
            return false;
        }
        hash_end = sec_va;
        if (has_security_dir) *has_security_dir = true;
    } else if (sec_va != 0) {
        return false;
    }

    BCryptSha256 hasher;
    if (!hasher.update(data.data(), checksum_offset)) return false;
    if (!hasher.update(data.data() + checksum_offset + 4U, sec_dir_offset - (checksum_offset + 4U))) {
        return false;
    }
    if (!hasher.update(data.data() + sec_dir_offset + 8U, hash_end - (sec_dir_offset + 8U))) {
        return false;
    }
    return hasher.finish(out_hex);
}

bool verify_airframe_dll_bytes(
    std::span<const std::byte> data,
    const char* expected_raw_sha256,
    const char* expected_auth_sha256) noexcept {
    if (data.empty() || !expected_raw_sha256 || !expected_auth_sha256) return false;
    bool has_security_dir = false;
    std::string auth_hex;
    if (!pe_authenticode_sha256_hex(data, auth_hex, &has_security_dir)) return false;
    if (auth_hex != expected_auth_sha256) return false;
    if (has_security_dir) {
        // Signed PE32+ image: Authenticode digest matched every byte outside
        // the PE checksum, security directory entry, and trailing certificate.
        return true;
    }
    std::string raw_hex;
    return sha256_hex(data, raw_hex) && raw_hex == expected_raw_sha256;
}

bool verify_airframe_dll_file(
    const std::filesystem::path& path,
    const char* expected_raw_sha256,
    const char* expected_auth_sha256) noexcept {
    std::vector<std::byte> bytes;
    return read_file_bytes(path, bytes) &&
           verify_airframe_dll_bytes(bytes, expected_raw_sha256, expected_auth_sha256);
}

bool verify_raw_asset_file(
    const std::filesystem::path& path,
    const char* expected_sha256) noexcept {
    if (!expected_sha256) return false;
    std::vector<std::byte> bytes;
    std::string actual;
    return read_file_bytes(path, bytes) && sha256_hex(bytes, actual) && actual == expected_sha256;
}

#if defined(_M_X64) || defined(__x86_64__)
namespace {

// Minimal ABI-compatible CUDA Driver API declarations resolved dynamically
// from System32\nvcuda.dll. Matches CUDA 11.8+ cuda.h on Windows x64.
using CUresult = int;
using CUdevice = int;
using CUdeviceptr = std::uint64_t;
struct CUctx_st;
struct CUmod_st;
struct CUfunc_st;
struct CUstream_st;
struct CUextMemory_st;
struct CUextSemaphore_st;
using CUcontext = CUctx_st*;
using CUmodule = CUmod_st*;
using CUfunction = CUfunc_st*;
using CUstream = CUstream_st*;
using CUexternalMemory = CUextMemory_st*;
using CUexternalSemaphore = CUextSemaphore_st*;

constexpr CUresult kCudaSuccess = 0;
constexpr unsigned int kCuStreamNonBlocking = 1U;
constexpr int kCuDeviceAttrComputeMajor = 75;
constexpr int kCuDeviceAttrComputeMinor = 76;
constexpr int kCuExtMemHandleTypeD3D12Resource = 5;
constexpr unsigned int kCuExtMemDedicated = 1U;
constexpr int kCuExtSemHandleTypeD3D12Fence = 4;

struct CudaExternalMemoryHandleDesc {
    int type;
    union {
        int fd;
        struct {
            void* handle;
            const void* name;
        } win32;
        const void* nvSciBufObject;
    } handle;
    unsigned long long size;
    unsigned int flags;
    unsigned int reserved[16];
};

struct CudaExternalMemoryBufferDesc {
    unsigned long long offset;
    unsigned long long size;
    unsigned int flags;
    unsigned int reserved[16];
};

struct CudaExternalSemaphoreHandleDesc {
    int type;
    union {
        int fd;
        struct {
            void* handle;
            const void* name;
        } win32;
        const void* nvSciSyncObj;
    } handle;
    unsigned int flags;
    unsigned int reserved[16];
};

struct CudaExternalSemaphoreSignalParams {
    struct {
        struct {
            unsigned long long value;
        } fence;
        union {
            void* fence;
            unsigned long long reserved;
        } nvSciSync;
        struct {
            unsigned long long key;
        } keyedMutex;
        unsigned int reserved[12];
    } params;
    unsigned int flags;
    unsigned int reserved[16];
};

struct CudaExternalSemaphoreWaitParams {
    struct {
        struct {
            unsigned long long value;
        } fence;
        union {
            void* fence;
            unsigned long long reserved;
        } nvSciSync;
        struct {
            unsigned long long key;
            unsigned int timeoutMs;
        } keyedMutex;
        unsigned int reserved[10];
    } params;
    unsigned int flags;
    unsigned int reserved[16];
};

struct CudaApi {
    HMODULE module{};
    CUresult(__stdcall* cuInit)(unsigned int){};
    CUresult(__stdcall* cuGetErrorString)(CUresult, const char**){};
    CUresult(__stdcall* cuDeviceGetCount)(int*){};
    CUresult(__stdcall* cuDeviceGet)(CUdevice*, int){};
    CUresult(__stdcall* cuDeviceGetLuid)(char*, unsigned int*, CUdevice){};
    CUresult(__stdcall* cuDeviceGetAttribute)(int*, int, CUdevice){};
    CUresult(__stdcall* cuDevicePrimaryCtxRetain)(CUcontext*, CUdevice){};
    CUresult(__stdcall* cuDevicePrimaryCtxRelease)(CUdevice){};
    CUresult(__stdcall* cuCtxPushCurrent)(CUcontext){};
    CUresult(__stdcall* cuCtxPopCurrent)(CUcontext*){};
    CUresult(__stdcall* cuStreamCreate)(CUstream*, unsigned int){};
    CUresult(__stdcall* cuStreamDestroy)(CUstream){};
    CUresult(__stdcall* cuStreamSynchronize)(CUstream){};
    CUresult(__stdcall* cuModuleLoadData)(CUmodule*, const void*){};
    CUresult(__stdcall* cuModuleUnload)(CUmodule){};
    CUresult(__stdcall* cuModuleGetFunction)(CUfunction*, CUmodule, const char*){};
    CUresult(__stdcall* cuLaunchKernel)(
        CUfunction,
        unsigned int, unsigned int, unsigned int,
        unsigned int, unsigned int, unsigned int,
        unsigned int, CUstream, void**, void**){};
    CUresult(__stdcall* cuMemAlloc)(CUdeviceptr*, std::size_t){};
    CUresult(__stdcall* cuMemFree)(CUdeviceptr){};
    CUresult(__stdcall* cuImportExternalMemory)(CUexternalMemory*, const CudaExternalMemoryHandleDesc*){};
    CUresult(__stdcall* cuDestroyExternalMemory)(CUexternalMemory){};
    CUresult(__stdcall* cuExternalMemoryGetMappedBuffer)(
        CUdeviceptr*, CUexternalMemory, const CudaExternalMemoryBufferDesc*){};
    CUresult(__stdcall* cuImportExternalSemaphore)(
        CUexternalSemaphore*, const CudaExternalSemaphoreHandleDesc*){};
    CUresult(__stdcall* cuDestroyExternalSemaphore)(CUexternalSemaphore){};
    CUresult(__stdcall* cuWaitExternalSemaphoresAsync)(
        const CUexternalSemaphore*, const CudaExternalSemaphoreWaitParams*, unsigned int, CUstream){};
    CUresult(__stdcall* cuSignalExternalSemaphoresAsync)(
        const CUexternalSemaphore*, const CudaExternalSemaphoreSignalParams*, unsigned int, CUstream){};

    template <class T>
    bool load_sym(T& fn, const char* primary, const char* fallback = nullptr) noexcept {
        FARPROC p = GetProcAddress(module, primary);
        if (!p && fallback) p = GetProcAddress(module, fallback);
        fn = reinterpret_cast<T>(p);
        return fn != nullptr;
    }

    bool load() noexcept {
        module = LoadLibraryExW(L"nvcuda.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!module) return false;
        const bool ok =
            load_sym(cuInit, "cuInit") &&
            load_sym(cuGetErrorString, "cuGetErrorString") &&
            load_sym(cuDeviceGetCount, "cuDeviceGetCount") &&
            load_sym(cuDeviceGet, "cuDeviceGet") &&
            load_sym(cuDeviceGetLuid, "cuDeviceGetLuid") &&
            load_sym(cuDeviceGetAttribute, "cuDeviceGetAttribute") &&
            load_sym(cuDevicePrimaryCtxRetain, "cuDevicePrimaryCtxRetain") &&
            load_sym(cuDevicePrimaryCtxRelease, "cuDevicePrimaryCtxRelease_v2", "cuDevicePrimaryCtxRelease") &&
            load_sym(cuCtxPushCurrent, "cuCtxPushCurrent_v2", "cuCtxPushCurrent") &&
            load_sym(cuCtxPopCurrent, "cuCtxPopCurrent_v2", "cuCtxPopCurrent") &&
            load_sym(cuStreamCreate, "cuStreamCreate") &&
            load_sym(cuStreamDestroy, "cuStreamDestroy_v2", "cuStreamDestroy") &&
            load_sym(cuStreamSynchronize, "cuStreamSynchronize") &&
            load_sym(cuModuleLoadData, "cuModuleLoadData") &&
            load_sym(cuModuleUnload, "cuModuleUnload") &&
            load_sym(cuModuleGetFunction, "cuModuleGetFunction") &&
            load_sym(cuLaunchKernel, "cuLaunchKernel") &&
            load_sym(cuMemAlloc, "cuMemAlloc_v2", "cuMemAlloc") &&
            load_sym(cuMemFree, "cuMemFree_v2", "cuMemFree") &&
            load_sym(cuImportExternalMemory, "cuImportExternalMemory") &&
            load_sym(cuDestroyExternalMemory, "cuDestroyExternalMemory") &&
            load_sym(cuExternalMemoryGetMappedBuffer, "cuExternalMemoryGetMappedBuffer") &&
            load_sym(cuImportExternalSemaphore, "cuImportExternalSemaphore") &&
            load_sym(cuDestroyExternalSemaphore, "cuDestroyExternalSemaphore") &&
            load_sym(cuWaitExternalSemaphoresAsync, "cuWaitExternalSemaphoresAsync") &&
            load_sym(cuSignalExternalSemaphoresAsync, "cuSignalExternalSemaphoresAsync");
        if (!ok) {
            FreeLibrary(module);
            module = nullptr;
        }
        return ok;
    }

    ~CudaApi() {
        if (module) FreeLibrary(module);
    }
};

struct ScopedCudaContext {
    const CudaApi& cu;
    bool pushed{};
    ScopedCudaContext(const CudaApi& api, CUcontext ctx) : cu(api) {
        if (cu.cuCtxPushCurrent(ctx) != kCudaSuccess) {
            throw std::runtime_error("cuCtxPushCurrent failed");
        }
        pushed = true;
    }
    ~ScopedCudaContext() {
        if (pushed) {
            CUcontext ignored{};
            cu.cuCtxPopCurrent(&ignored);
        }
    }
    ScopedCudaContext(const ScopedCudaContext&) = delete;
    ScopedCudaContext& operator=(const ScopedCudaContext&) = delete;
};

void check_cu(CUresult status) {
    if (status != kCudaSuccess) {
        throw std::runtime_error("CUDA driver error");
    }
}

void close_handle_if_valid(HANDLE& h) noexcept {
    if (h && h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        h = nullptr;
    }
}

}  // namespace

struct Engine::Impl {
    std::mutex mutex;
    CudaApi cu;
    HMODULE afx_lib{};
    void* (*afx_create)(const wchar_t*, int, int, int, char*, int){};
    void (*afx_destroy)(void*){};
    int (*afx_run)(void*, CUdeviceptr, CUdeviceptr, float*, CUdeviceptr, CUdeviceptr, CUstream, char*, int){};

    CUdevice device{};
    CUcontext context{};
    CUstream stream{};
    CUmodule planes_module{};
    CUfunction expand_fn{};
    CUfunction combine_fn{};
    std::uint64_t luid{};
    std::filesystem::path root_dir;
    std::filesystem::path weights_path;
    AirFramePrecision active_precision{AirFramePrecision::unsupported};

    std::atomic<bool> live{false};
    std::atomic<std::uint64_t> execution_updated_ms{0};
    std::atomic<std::uint64_t> allocated_bytes{0};

    bool load_airframe_pair(AirFramePrecision target) noexcept {
        const bool want_fp8 = target == AirFramePrecision::fp8;
        const auto dll_path = want_fp8
            ? (root_dir / L"fp8" / L"airframexr_rife.dll")
            : (root_dir / L"airframexr_rife.dll");
        const auto wgt_path = want_fp8
            ? (root_dir / L"fp8" / L"rife44.afxw")
            : (root_dir / L"rife44.afxw");
        const char* raw_sha = want_fp8 ? kAirFrameFp8DllRawSha256 : kAirFrameFp16DllRawSha256;
        const char* auth_sha = want_fp8 ? kAirFrameFp8DllAuthenticodeSha256 : kAirFrameFp16DllAuthenticodeSha256;
        const char* wgt_sha = want_fp8 ? kAirFrameFp8WeightsSha256 : kAirFrameFp16WeightsSha256;
        if (!verify_airframe_dll_file(dll_path, raw_sha, auth_sha)) return false;
        if (!verify_raw_asset_file(wgt_path, wgt_sha)) return false;

        HMODULE lib = LoadLibraryExW(
            dll_path.c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!lib) return false;
        auto load_afx = [&](auto& fn, const char* name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(GetProcAddress(lib, name));
            return fn != nullptr;
        };
        int (*abi)(){};
        decltype(afx_create) create_fn{};
        decltype(afx_destroy) destroy_fn{};
        decltype(afx_run) run_fn{};
        if (!load_afx(abi, "afx_rife_abi") || abi() != 1 ||
            !load_afx(create_fn, "afx_rife_create") ||
            !load_afx(destroy_fn, "afx_rife_destroy") ||
            !load_afx(run_fn, "afx_rife_run")) {
            FreeLibrary(lib);
            return false;
        }
        if (afx_lib) FreeLibrary(afx_lib);
        afx_lib = lib;
        afx_create = create_fn;
        afx_destroy = destroy_fn;
        afx_run = run_fn;
        weights_path = wgt_path;
        active_precision = target;
        return true;
    }

    struct ExternalBuffer {
        const CudaApi* cu{};
        CUexternalMemory memory{};
        CUdeviceptr ptr{};

        ExternalBuffer() = default;
        ExternalBuffer(const ExternalBuffer&) = delete;
        ExternalBuffer& operator=(const ExternalBuffer&) = delete;

        void attach(const CudaApi& api, HANDLE nt_handle, std::uint64_t alloc_bytes, std::size_t mapped_bytes) {
            cu = &api;
            CudaExternalMemoryHandleDesc desc{};
            desc.type = kCuExtMemHandleTypeD3D12Resource;
            desc.flags = kCuExtMemDedicated;
            desc.handle.win32.handle = nt_handle;
            desc.size = alloc_bytes;
            const CUresult status = api.cuImportExternalMemory(&memory, &desc);
            close_handle_if_valid(nt_handle);
            check_cu(status);
            CudaExternalMemoryBufferDesc mapping{};
            mapping.offset = 0;
            mapping.size = mapped_bytes;
            check_cu(api.cuExternalMemoryGetMappedBuffer(&ptr, memory, &mapping));
        }

        ~ExternalBuffer() {
            if (!cu) return;
            if (ptr) cu->cuMemFree(ptr);
            if (memory) cu->cuDestroyExternalMemory(memory);
        }
    };

    struct ExternalSemaphore {
        const CudaApi* cu{};
        CUexternalSemaphore sem{};

        ExternalSemaphore() = default;
        ExternalSemaphore(const ExternalSemaphore&) = delete;
        ExternalSemaphore& operator=(const ExternalSemaphore&) = delete;

        void attach(const CudaApi& api, HANDLE nt_handle) {
            cu = &api;
            CudaExternalSemaphoreHandleDesc desc{};
            desc.type = kCuExtSemHandleTypeD3D12Fence;
            desc.handle.win32.handle = nt_handle;
            desc.flags = 0;
            const CUresult status = api.cuImportExternalSemaphore(&sem, &desc);
            close_handle_if_valid(nt_handle);
            check_cu(status);
        }

        ~ExternalSemaphore() {
            if (cu && sem) cu->cuDestroyExternalSemaphore(sem);
        }
    };

    // All fractional banks with identical (w, h, eyes) share one AirFrameXR
    // network instance and scratch tensors, serialized by FIFO stream order.
    struct Graph {
        Impl& owner;
        void* handle{};
        int w{}, h{}, eyes{}, pw{}, ph{};
        CUdeviceptr a{}, b{}, flow{}, mask{};
        std::uint64_t scratch_bytes{};

        explicit Graph(Impl& parent) : owner(parent) {}

        void prepare(int width, int height, int n) {
            w = width;
            h = height;
            eyes = n;
            pw = (w + 31) & ~31;
            ph = (h + 31) & ~31;
            const std::size_t plane_bytes = static_cast<std::size_t>(pw) * ph * n * sizeof(float);
            check_cu(owner.cu.cuMemAlloc(&a, plane_bytes * 3U));
            check_cu(owner.cu.cuMemAlloc(&b, plane_bytes * 3U));
            check_cu(owner.cu.cuMemAlloc(&flow, plane_bytes * 4U));
            check_cu(owner.cu.cuMemAlloc(&mask, plane_bytes));
            scratch_bytes = static_cast<std::uint64_t>(plane_bytes) * 11U;
            owner.allocated_bytes.fetch_add(scratch_bytes, std::memory_order_relaxed);
            char error[512]{};
            handle = owner.afx_create(owner.weights_path.c_str(), n, pw, ph, error, sizeof(error));
            if (!handle && owner.active_precision == AirFramePrecision::fp8 && owner.banks.size() <= 1) {
                // Automatic safety fallback: if 2.0.7 FP8 fails graph creation on
                // an RTX 40/50 card/driver, switch cleanly to revised 2.0.6 FP16.
                if (owner.load_airframe_pair(AirFramePrecision::fp16)) {
                    error[0] = '\0';
                    handle = owner.afx_create(owner.weights_path.c_str(), n, pw, ph, error, sizeof(error));
                }
            }
            if (!handle) {
                throw std::runtime_error(error[0] ? error : "afx_rife_create failed");
            }
        }

        void enqueue_infer(ExternalBuffer* buffers, float fraction) {
            if (!(fraction >= 0.05F && fraction <= 0.95F)) {
                throw std::invalid_argument("Invalid RIFE fraction");
            }
            for (int i = 0; i < 2; ++i) {
                CUdeviceptr dst = i ? b : a;
                void* args[]{&buffers[i].ptr, &dst, &w, &h, &pw, &ph};
                check_cu(owner.cu.cuLaunchKernel(
                    owner.expand_fn,
                    static_cast<unsigned int>(pw / 16),
                    static_cast<unsigned int>(ph / 16),
                    static_cast<unsigned int>(eyes * 3),
                    16U, 16U, 1U,
                    0U, owner.stream, args, nullptr));
            }
            float times[2]{fraction, fraction};
            char error[512]{};
            if (owner.afx_run(handle, a, b, times, flow, mask, owner.stream, error, sizeof(error)) != 0) {
                throw std::runtime_error(error[0] ? error : "afx_rife_run failed");
            }
            void* args[]{&flow, &mask, &buffers[2].ptr, &w, &h, &pw, &ph};
            check_cu(owner.cu.cuLaunchKernel(
                owner.combine_fn,
                static_cast<unsigned int>(pw / 16),
                static_cast<unsigned int>(ph / 16),
                static_cast<unsigned int>(eyes),
                16U, 16U, 1U,
                0U, owner.stream, args, nullptr));
        }

        ~Graph() {
            if (owner.stream) owner.cu.cuStreamSynchronize(owner.stream);
            if (handle && owner.afx_destroy) owner.afx_destroy(handle);
            for (CUdeviceptr ptr : {a, b, flow, mask}) {
                if (ptr) owner.cu.cuMemFree(ptr);
            }
            if (scratch_bytes) {
                owner.allocated_bytes.fetch_sub(scratch_bytes, std::memory_order_relaxed);
            }
        }
    };

    struct Bank {
        std::shared_ptr<Graph> graph;
        ExternalBuffer buffers[3];
        ExternalSemaphore semaphore;
    };

    std::map<std::uint64_t, Bank> banks;

    void wait_sem(CUexternalSemaphore sem, std::uint64_t value) {
        CudaExternalSemaphoreWaitParams params{};
        params.params.fence.value = value;
        check_cu(cu.cuWaitExternalSemaphoresAsync(&sem, &params, 1U, stream));
    }

    void signal_sem(CUexternalSemaphore sem, std::uint64_t value) {
        CudaExternalSemaphoreSignalParams params{};
        params.params.fence.value = value;
        check_cu(cu.cuSignalExternalSemaphoresAsync(&sem, &params, 1U, stream));
    }

    ~Impl() {
        live.store(false, std::memory_order_release);
        if (context) {
            if (cu.cuCtxPushCurrent(context) == kCudaSuccess) {
                if (stream) cu.cuStreamSynchronize(stream);
                banks.clear();
                if (planes_module) cu.cuModuleUnload(planes_module);
                if (stream) cu.cuStreamDestroy(stream);
                CUcontext ignored{};
                cu.cuCtxPopCurrent(&ignored);
            }
            cu.cuDevicePrimaryCtxRelease(device);
        }
        if (afx_lib) FreeLibrary(afx_lib);
    }
};

Engine::Engine() = default;
Engine::~Engine() = default;

HRESULT Engine::open(const std::filesystem::path& root, std::uint64_t requested_luid) noexcept {
    try {
        auto p = std::make_unique<Impl>();
        p->root_dir = root;

        const auto ptx_path = root / L"planes.ptx";
        std::vector<std::byte> ptx_bytes;
        if (!read_file_bytes(ptx_path, ptx_bytes)) return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        ptx_bytes.push_back(std::byte{0});

        if (!p->cu.load()) return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);

        check_cu(p->cu.cuInit(0));
        int count{};
        check_cu(p->cu.cuDeviceGetCount(&count));
        bool matched = false;
        int matched_major{}, matched_minor{};
        for (int i = 0; i < count; ++i) {
            CUdevice candidate{};
            check_cu(p->cu.cuDeviceGet(&candidate, i));
            std::uint64_t identity{};
            unsigned int mask{};
            if (p->cu.cuDeviceGetLuid(reinterpret_cast<char*>(&identity), &mask, candidate) != kCudaSuccess ||
                identity != requested_luid) {
                continue;
            }
            check_cu(p->cu.cuDeviceGetAttribute(&matched_major, kCuDeviceAttrComputeMajor, candidate));
            check_cu(p->cu.cuDeviceGetAttribute(&matched_minor, kCuDeviceAttrComputeMinor, candidate));
            if (matched_major * 10 + matched_minor < 86) return E_NOTIMPL;

            p->device = candidate;
            p->luid = requested_luid;
            matched = true;
            break;
        }
        if (!matched) return DXGI_ERROR_NOT_FOUND;

        wchar_t force_env[16]{};
        const DWORD force_len = GetEnvironmentVariableW(L"OFXR_RIFE_FORCE_FP16", force_env, 16);
        const bool force_fp16 = force_len > 0 && force_env[0] == L'1';
        const bool fp8_present =
            std::filesystem::is_regular_file(root / L"fp8" / L"airframexr_rife.dll") &&
            std::filesystem::is_regular_file(root / L"fp8" / L"rife44.afxw");
        const AirFramePrecision target =
            select_airframe_precision(matched_major, matched_minor, fp8_present, force_fp16);
        if (target == AirFramePrecision::unsupported) return E_NOTIMPL;

        if (!p->load_airframe_pair(target)) {
            if (target != AirFramePrecision::fp8 || !p->load_airframe_pair(AirFramePrecision::fp16)) {
                return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
            }
        }

        check_cu(p->cu.cuDevicePrimaryCtxRetain(&p->context, p->device));
        {
            ScopedCudaContext guard(p->cu, p->context);
            check_cu(p->cu.cuStreamCreate(&p->stream, kCuStreamNonBlocking));
            check_cu(p->cu.cuModuleLoadData(&p->planes_module, ptx_bytes.data()));
            check_cu(p->cu.cuModuleGetFunction(&p->expand_fn, p->planes_module, "expand"));
            check_cu(p->cu.cuModuleGetFunction(&p->combine_fn, p->planes_module, "combine"));
        }

        p->live.store(true, std::memory_order_release);
        impl_ = std::move(p);
        return S_OK;
    } catch (HRESULT hr) {
        return hr;
    } catch (...) {
        return E_FAIL;
    }
}

HRESULT Engine::configure(
    std::uint64_t bank_id,
    int width,
    int height,
    int eyes,
    const std::array<BankBufferImport, 3>& buffers,
    HANDLE fence_nt_handle) noexcept {
    // Copy handles so we guarantee every NT handle is closed even on early exit.
    std::array<HANDLE, 3> mem_handles{buffers[0].nt_handle, buffers[1].nt_handle, buffers[2].nt_handle};
    HANDLE sem_handle = fence_nt_handle;
    auto close_remaining = [&]() noexcept {
        for (auto& h : mem_handles) close_handle_if_valid(h);
        close_handle_if_valid(sem_handle);
    };

    try {
        if (!impl_ || !impl_->live.load(std::memory_order_acquire) ||
            width <= 0 || width > 16384 || height <= 0 || height > 16384 ||
            (eyes != 1 && eyes != 2)) {
            close_remaining();
            return E_INVALIDARG;
        }
        auto& p = *impl_;
        std::scoped_lock lock(p.mutex);
        ScopedCudaContext guard(p.cu, p.context);
        auto [it, added] = p.banks.try_emplace(bank_id);
        if (!added) {
            close_remaining();
            return E_INVALIDARG;
        }
        try {
            auto& bank = it->second;
            for (const auto& [other_id, other] : p.banks) {
                if (other_id == bank_id) continue;
                if (other.graph && other.graph->w == width && other.graph->h == height &&
                    other.graph->eyes == eyes) {
                    bank.graph = other.graph;
                    break;
                }
            }
            if (!bank.graph) {
                bank.graph = std::make_shared<Impl::Graph>(p);
                bank.graph->prepare(width, height, eyes);
            }

            for (std::size_t i = 0; i < 3; ++i) {
                HANDLE h = mem_handles[i];
                mem_handles[i] = nullptr;
                bank.buffers[i].attach(p.cu, h, buffers[i].alloc_bytes, buffers[i].mapped_bytes);
            }
            {
                HANDLE h = sem_handle;
                sem_handle = nullptr;
                bank.semaphore.attach(p.cu, h);
            }
        } catch (...) {
            p.banks.erase(it);
            throw;
        }
        return S_OK;
    } catch (...) {
        close_remaining();
        return E_FAIL;
    }
}

HRESULT Engine::release(std::uint64_t bank_id) noexcept {
    try {
        if (!impl_) return S_OK;
        auto& p = *impl_;
        std::scoped_lock lock(p.mutex);
        ScopedCudaContext guard(p.cu, p.context);
        if (p.stream) p.cu.cuStreamSynchronize(p.stream);
        p.banks.erase(bank_id);
        return S_OK;
    } catch (...) {
        return E_FAIL;
    }
}

HRESULT Engine::infer(
    std::uint64_t bank_id,
    int model,
    float fraction,
    std::uint64_t wait_value,
    std::uint64_t signal_value,
    std::int32_t* backend_flags) noexcept {
    const BatchInferItem item{bank_id, model, fraction};
    return infer_batch(bank_id, {&item, 1}, wait_value, signal_value, backend_flags);
}

HRESULT Engine::infer_batch(
    std::uint64_t sync_bank_id,
    std::span<const BatchInferItem> items,
    std::uint64_t wait_value,
    std::uint64_t signal_value,
    std::int32_t* backend_flags) noexcept {
    try {
        if (!impl_ || !impl_->live.load(std::memory_order_acquire) || items.empty()) {
            return E_INVALIDARG;
        }
        // Validate every request before touching the CUDA stream so a rejected
        // call never leaves an unmatched external semaphore wait/signal.
        for (const auto& item : items) {
            if (item.model != 3 || !(item.fraction >= 0.05F && item.fraction <= 0.95F)) {
                return E_INVALIDARG;
            }
        }
        auto& p = *impl_;
        std::scoped_lock lock(p.mutex);
        auto sync_it = p.banks.find(sync_bank_id);
        if (sync_it == p.banks.end()) return E_INVALIDARG;
        for (const auto& item : items) {
            if (p.banks.find(item.bank_id) == p.banks.end()) return E_INVALIDARG;
        }

        ScopedCudaContext guard(p.cu, p.context);
        const CUexternalSemaphore sem = sync_it->second.semaphore.sem;
        p.wait_sem(sem, wait_value);
        try {
            for (const auto& item : items) {
                auto& bank = p.banks.at(item.bank_id);
                bank.graph->enqueue_infer(bank.buffers, item.fraction);
            }
            p.signal_sem(sem, signal_value);
        } catch (...) {
            // Ensure D3D12 never deadlocks on a partially enqueued signal if a
            // CUDA launch fails; caller will still fail and tear down.
            p.cu.cuStreamSynchronize(p.stream);
            throw;
        }

        p.execution_updated_ms.store(GetTickCount64(), std::memory_order_release);
        if (backend_flags) {
            // bit 2 = active protocol receipt, bit 5 (32) = AirFrameXR CUDA,
            // bit 6 (64) = in-process GPU-synced execution,
            // bit 7 (128) = AirFrameXR 2.0.7 FP8 precision active.
            *backend_flags = 4 | 32 | 64 | (p.active_precision == AirFramePrecision::fp8 ? 128 : 0);
        }
        return S_OK;
    } catch (...) {
        return E_FAIL;
    }
}

bool Engine::alive() const noexcept {
    return impl_ && impl_->live.load(std::memory_order_acquire);
}

AirFramePrecision Engine::precision() const noexcept {
    return impl_ ? impl_->active_precision : AirFramePrecision::unsupported;
}

RifeExecutionStatus Engine::execution() const noexcept {
    if (!impl_) return {};
    const auto updated = impl_->execution_updated_ms.load(std::memory_order_acquire);
    const auto now = GetTickCount64();
    const bool active = alive() && updated && now >= updated && now - updated < 5000;
    return {updated, active, false, false, 0U, false, RifeCompileProgress{}, active};
}

RifeMemoryStatus Engine::memory() const noexcept {
    if (!impl_ || !alive()) return {};
    const auto bytes = impl_->allocated_bytes.load(std::memory_order_relaxed);
    return {GetTickCount64(), bytes, bytes, GetCurrentProcessId(), true, bytes > 0};
}

namespace {
std::mutex g_inproc_registry_mutex;
std::map<std::uint64_t, std::weak_ptr<Engine>> g_inproc_engines;
}  // namespace

std::shared_ptr<Engine> engine_for(const std::filesystem::path& root, std::uint64_t luid) {
    std::scoped_lock lock(g_inproc_registry_mutex);
    auto existing = g_inproc_engines[luid].lock();
    if (existing && existing->alive()) return existing;
    auto created = std::make_shared<Engine>();
    const HRESULT hr = created->open(root, luid);
    if (FAILED(hr)) throw hr;
    g_inproc_engines[luid] = created;
    return created;
}

RifeExecutionStatus inproc_execution_status() noexcept {
    try {
        std::unique_lock lock(g_inproc_registry_mutex, std::try_to_lock);
        if (!lock.owns_lock()) return {};
        RifeExecutionStatus result;
        for (const auto& [luid, weak] : g_inproc_engines) {
            (void)luid;
            if (auto engine = weak.lock()) {
                const auto value = engine->execution();
                if (!value.active) continue;
                result.updated_ms = std::max(result.updated_ms, value.updated_ms);
                result.active = true;
                result.airframe = true;
            }
        }
        return result;
    } catch (...) {
        return {};
    }
}

RifeMemoryStatus inproc_memory_for_adapter(std::uint64_t luid) noexcept {
    try {
        std::unique_lock lock(g_inproc_registry_mutex, std::try_to_lock);
        if (!lock.owns_lock()) return {0, 0, 0, 0, true, false};
        auto found = g_inproc_engines.find(luid);
        if (found == g_inproc_engines.end()) return {};
        auto engine = found->second.lock();
        lock.unlock();
        return engine ? engine->memory() : RifeMemoryStatus{};
    } catch (...) {
        return {};
    }
}

#endif  // defined(_M_X64) || defined(__x86_64__)

}  // namespace xrfg::rife_inproc
