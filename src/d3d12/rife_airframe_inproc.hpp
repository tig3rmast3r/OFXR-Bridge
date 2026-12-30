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

// AirFrameXR v2.0.0 pinned asset hashes.
inline constexpr const char* kAirFrameDllRawSha256 =
    "bb187ba39d43615a1fc7e547534f3aa68928383c63bdf62f5037e3bb1d8f9eb9";
inline constexpr const char* kAirFrameDllAuthenticodeSha256 =
    "609f6dcf7ab17adefb7bf45c5d10b1fb4ddc6fa055c66ff16ea8e4e66ef364a4";
inline constexpr const char* kAirFrameWeightsSha256 =
    "c844ab0f69a154abafa840bc7906c7084bb5299950a65aeb585b15742e78e18f";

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

// Verifies airframexr_rife.dll bytes: accepts either an unsigned file whose raw
// SHA-256 matches `expected_raw_sha256`, or an Authenticode-signed PE32+ image
// whose PE Authenticode digest matches `expected_auth_sha256`.
bool verify_airframe_dll_bytes(
    std::span<const std::byte> data,
    const char* expected_raw_sha256 = kAirFrameDllRawSha256,
    const char* expected_auth_sha256 = kAirFrameDllAuthenticodeSha256) noexcept;

// Verifies an on-disk airframexr_rife.dll against the pinned v2.0.0 hashes.
bool verify_airframe_dll_file(const std::filesystem::path& path) noexcept;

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
    // matching `luid` (requires SM 8.6+).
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
