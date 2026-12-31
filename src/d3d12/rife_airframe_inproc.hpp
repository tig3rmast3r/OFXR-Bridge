#pragma once
#include "xrfg/d3d12_rife.hpp"
#include <windows.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>

namespace xrfg::rife_inproc {

// AirFrameXR v2.0.6 revised (FP16 + CUDA Graph + FP16 accum in fine blocks,
// sm_86 / sm_120 / compute_86 PTX, weight layout 2) -- used on RTX 30XX and as
// the universal SM >= 8.6 fallback.
inline constexpr const char* kAirFrameFp16DllRawSha256 =
    "c62beb8e4cfc02e6d337a49dcaf27910b1aadcb32fe57beaa0842bdd66bfe6f8";
inline constexpr const char* kAirFrameFp16DllAuthenticodeSha256 =
    "b3c323f923fa3a45c3dcbdfde8e4f54041e5562129e3b9cc7608b9374aea2840";
inline constexpr const char* kAirFrameFp16WeightsSha256 =
    "c844ab0f69a154abafa840bc7906c7084bb5299950a65aeb585b15742e78e18f";

// AirFrameXR v2.0.7 (FP8 E4M3 + CUDA Graph + deferred motion pyramid,
// sm_89 / sm_120 native, weight layout 208) -- used on RTX 40XX and RTX 50XX.
inline constexpr const char* kAirFrameFp8DllRawSha256 =
    "301049753844b56edd29168ab683ef771618e8f320609133c4e848e7d1b2c0e8";
inline constexpr const char* kAirFrameFp8DllAuthenticodeSha256 =
    "e0c22eed7484a058c518e006b85d15d1b4cc5cff7aa8c0641207447d8b135492";
inline constexpr const char* kAirFrameFp8WeightsSha256 =
    "b38fe9bcbc4620c77b8ae235d5c6877fad26fa6a5ff6de746780ac2ab38ec48f";

// Backwards-compatible aliases pointing to the default FP16 (2.0.6) asset pair.
inline constexpr const char* kAirFrameDllRawSha256 = kAirFrameFp16DllRawSha256;
inline constexpr const char* kAirFrameDllAuthenticodeSha256 = kAirFrameFp16DllAuthenticodeSha256;
inline constexpr const char* kAirFrameWeightsSha256 = kAirFrameFp16WeightsSha256;

enum class AirFramePrecision {
    unsupported = 0,
    fp16 = 1,  // AirFrameXR 2.0.6 revised (sm_86+, layout 2)
    fp8 = 2,   // AirFrameXR 2.0.7 FP8 (sm_89 / sm_120, layout 208)
};

// Selects the optimal AirFrameXR backend for a CUDA compute capability.
// - Below SM 8.6 -> unsupported
// - SM 8.9 (RTX 40) or SM 12.0 (RTX 50) -> fp8 when available & not forced to fp16
// - SM 8.6 (RTX 30) and all other SM >= 8.6 GPUs -> fp16 (includes compute_86 PTX)
[[nodiscard]] constexpr AirFramePrecision select_airframe_precision(
    int major,
    int minor,
    bool fp8_available,
    bool force_fp16 = false) noexcept {
    if (major * 10 + minor < 86) return AirFramePrecision::unsupported;
    const bool fp8_gpu = (major == 8 && minor == 9) || (major == 12 && minor == 0);
    if (fp8_gpu && fp8_available && !force_fp16) return AirFramePrecision::fp8;
    return AirFramePrecision::fp16;
}

// Computes lowercase hex SHA-256 over arbitrary bytes via Windows BCrypt.
bool sha256_hex(std::span<const std::byte> data, std::string& out_hex) noexcept;

// Computes the PE Authenticode SHA-256 digest (excluding the 4-byte PE
// CheckSum, the 8-byte IMAGE_DIRECTORY_ENTRY_SECURITY directory entry, and the
// trailing certificate table). Sets `has_security_dir` when a certificate table
// is present and validates that it sits strictly at the end of the image.
bool pe_authenticode_sha256_hex(
    std::span<const std::byte> data,
    std::string& out_hex,
    bool* has_security_dir = nullptr) noexcept;

// Verifies an airframexr_rife.dll image: accepts either an unsigned file whose
// raw SHA-256 matches `expected_raw_sha256`, or an Authenticode-signed PE32+
// image whose PE Authenticode digest matches `expected_auth_sha256`.
bool verify_airframe_dll_bytes(
    std::span<const std::byte> data,
    const char* expected_raw_sha256 = kAirFrameFp16DllRawSha256,
    const char* expected_auth_sha256 = kAirFrameFp16DllAuthenticodeSha256) noexcept;

// Verifies an on-disk airframexr_rife.dll against the specified pinned hashes.
bool verify_airframe_dll_file(
    const std::filesystem::path& path,
    const char* expected_raw_sha256 = kAirFrameFp16DllRawSha256,
    const char* expected_auth_sha256 = kAirFrameFp16DllAuthenticodeSha256) noexcept;

// Verifies an on-disk non-PE asset (e.g. rife44.afxw) by exact raw SHA-256.
bool verify_raw_asset_file(
    const std::filesystem::path& path,
    const char* expected_sha256) noexcept;

#if defined(_M_X64) || defined(__x86_64__)

struct BankBufferImport {
    HANDLE nt_handle{};         // Ownership transferred; always closed by configure().
    std::uint64_t alloc_bytes{};
    std::size_t mapped_bytes{};
};

struct BatchInferItem {
    std::uint64_t bank_id{};
    int model{};
    float fraction{};
};

// Process-local AirFrameXR CUDA engine shared per adapter LUID on x64.
// Dynamically loads nvcuda.dll (zero hard CUDA dependency) and synchronizes
// with D3D12 queues purely on the GPU via CUexternalSemaphore (D3D12 shared fence).
class Engine {
public:
    Engine();
    ~Engine();
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;

    // Opens and verifies assets in `root` and binds the CUDA primary context
    // matching `luid` (requires SM 8.6+). Automatically selects 2.0.7 FP8 on
    // RTX 40/50 (sm_89/sm_120) and revised 2.0.6 FP16 on RTX 30 (sm_86) & fallback.
    HRESULT open(const std::filesystem::path& root, std::uint64_t luid) noexcept;

    // Imports 3 D3D12 shared buffers and 1 D3D12 shared fence for `bank_id`.
    // Always closes the passed NT handles (both on success and failure).
    HRESULT configure(
        std::uint64_t bank_id,
        int width,
        int height,
        int eyes,
        const std::array<BankBufferImport, 3>& buffers,
        HANDLE fence_nt_handle) noexcept;

    // Releases `bank_id` after synchronizing the CUDA stream.
    HRESULT release(std::uint64_t bank_id) noexcept;

    // Enqueues asynchronous GPU wait(wait_value) -> expand -> RIFE -> combine
    // -> signal(signal_value) on `bank_id`'s shared fence. No CPU wait.
    HRESULT infer(
        std::uint64_t bank_id,
        int model,
        float fraction,
        std::uint64_t wait_value,
        std::uint64_t signal_value,
        std::int32_t* backend_flags = nullptr) noexcept;

    // Enqueues asynchronous GPU wait(wait_value) on `sync_bank_id`'s fence,
    // executes all items in order on the FIFO CUDA stream, then signals
    // `signal_value` on `sync_bank_id`'s fence. No CPU wait.
    HRESULT infer_batch(
        std::uint64_t sync_bank_id,
        std::span<const BatchInferItem> items,
        std::uint64_t wait_value,
        std::uint64_t signal_value,
        std::int32_t* backend_flags = nullptr) noexcept;

    bool alive() const noexcept;
    AirFramePrecision precision() const noexcept;
    RifeExecutionStatus execution() const noexcept;
    RifeMemoryStatus memory() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Shared per-LUID in-process engine registry.
std::shared_ptr<Engine> engine_for(const std::filesystem::path& root, std::uint64_t luid);
RifeExecutionStatus inproc_execution_status() noexcept;
RifeMemoryStatus inproc_memory_for_adapter(std::uint64_t luid) noexcept;

#endif  // defined(_M_X64) || defined(__x86_64__)

}  // namespace xrfg::rife_inproc
