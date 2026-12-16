#pragma once
// Ported from wilsjo2/OptiScaler-DLSSNR-PreSR-Multipass v0.10.3.3 (GPL-3.0).
// Records a complete Model A pass through NvAPI CUDA-on-D3D12 for hosted FP8
// and INT8 Pass-in-one / Original models without nvngx_dlssnr.dll.
// Original licensing is retained in licenses/. No OptiScaler runtime dependency.

#include <d3d12.h>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace NrHost {

struct Settings {
    unsigned style = 0;                 // 0 Standard, 1 Natural, 2 Cinematic
    float intensity = 1.f, structure = 1.f, tone = 0.f, skin = -1.f;
    bool autoMask = true;
    float mvScaleX = 1.f, mvScaleY = 1.f;
};

struct Options {
    bool enabled = false;
    std::filesystem::path plan, records;
    std::string recordsName = "fp8_set";   // <records>/<recordsName><set>.txt and .bin
    std::vector<std::pair<std::filesystem::path, std::string>> kernels; // folder, code ("" = GPU default)
    std::string code;                      // default code; "" = by GPU architecture
    bool lab = false, barriersAll = false;
    unsigned layout = 3109;
    std::filesystem::path trace, report;
    std::filesystem::path timing;
    bool callerTracksGpuLifetime = true;   // Caller holds the host until its command lists can no longer execute.
};

// INT8 uses the GPU's architecture and the kernels, plan and quantized records in int8/.
Options Int8Options(const std::filesystem::path& folder);
// FP8 uses the GPU's architecture and the kernels, plan and FP8 records in fp8/.
Options Fp8Options(const std::filesystem::path& folder);

class Host {
public:
    // Loads the plan, the kernel set(s) and the records of `set`; checks the GPU; allocates for width x height.
    static std::unique_ptr<Host> Create(ID3D12Device* device, const Options& options, unsigned width, unsigned height, unsigned set);
    ~Host();
    // Records one whole evaluation on `commands`. `motion` may be null only when `reset` is true.
    void Evaluate(ID3D12GraphicsCommandList* commands, ID3D12Resource* colour, ID3D12Resource* motion, ID3D12Resource* output,
                  const Settings& settings, bool reset);
    unsigned Width() const;
    unsigned Height() const;
    unsigned Set() const;
    unsigned long long Evaluations() const;
    std::string Status() const;
    struct Impl;
private:
    explicit Host(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl;
};

// After the GPU can no longer run lists that used this device's objects.
void ReleaseDevice(ID3D12Device* device);
void SetLog(void (*log)(const char* line));
void SetDriverQuery(void* query);

} // namespace NrHost
