#pragma once

#include "xrfg/foveated_dlss.hpp"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <unordered_map>

namespace xrfg::foveated {

// Lock-free lookup of the companion XR_APILAYER_OFXR_foveated.dll C-ABI table.
// Never loads any DLL itself: the OpenXR loader loads the companion layer when
// armed. Returns nullptr if the foveated layer is not loaded in this process.
[[nodiscard]] inline const ApiV1* resolve_api() noexcept {
    static std::atomic<const ApiV1*> cached{nullptr};
    if (const auto* api = cached.load(std::memory_order_acquire)) {
        return api;
    }
    const HMODULE mod = GetModuleHandleW(kFoveatedLayerDllName);
    if (!mod) return nullptr;
    const auto getter = reinterpret_cast<PFN_OFXR_GetFoveatedApiV1>(
        GetProcAddress(mod, kFoveatedApiExportName));
    if (!getter) return nullptr;
    const ApiV1* api = getter();
    if (!api || api->version != kApiVersion || api->size < sizeof(ApiV1)) {
        return nullptr;
    }
    cached.store(api, std::memory_order_release);
    return api;
}

inline std::atomic_bool& enabled_flag() noexcept {
    static std::atomic_bool flag{false};
    return flag;
}

inline std::atomic_bool& ever_enabled_flag() noexcept {
    static std::atomic_bool flag{false};
    return flag;
}

inline std::atomic_bool& synthesis_enabled_flag() noexcept {
    static std::atomic_bool flag{false};
    return flag;
}

inline void set_synthesis_enabled(bool enabled) noexcept {
    synthesis_enabled_flag().store(enabled, std::memory_order_release);
}

[[nodiscard]] inline bool is_synthesis_enabled() noexcept {
    return synthesis_enabled_flag().load(std::memory_order_acquire);
}

// Fast-path check used at the NGX SR evaluation boundary.
[[nodiscard]] inline bool is_enabled() noexcept {
    return enabled_flag().load(std::memory_order_acquire);
}

[[nodiscard]] inline bool was_ever_enabled() noexcept {
    return ever_enabled_flag().load(std::memory_order_acquire);
}

inline void configure_if_loaded(const RuntimeConfig& config) noexcept {
    enabled_flag().store(config.enabled, std::memory_order_release);
    if (config.enabled) ever_enabled_flag().store(true, std::memory_order_release);
    if (const auto* api = resolve_api(); api && api->configure) {
        api->configure(&config);
    }
}

[[nodiscard]] inline RuntimeTelemetry query_status_if_loaded() noexcept {
    RuntimeTelemetry out{};
    if (const auto* api = resolve_api(); api && api->query_status) {
        api->query_status(&out);
    }
    return out;
}

[[nodiscard]] inline bool query_eye_region_if_loaded(
    int eye_index,
    float out_disp_bounds[4],
    float out_feather_uv[2],
    bool* out_elliptical) noexcept {
    if (const auto* api = resolve_api(); api && api->query_eye_region) {
        return api->query_eye_region(eye_index, out_disp_bounds, out_feather_uv, out_elliptical);
    }
    return false;
}

// Process-local DLSS stream -> physical eye (0 = Left, 1 = Right) registry shared
// between OpenXR eye/guide resolution (openxr_layer / uevr_afr_osr) and the NGX
// SR evaluation boundary (ngx_guide_capture) so asymmetric XrFovf optical centers
// and canted gaze rays never swap Left and Right eye DLSS handles.
struct StreamEyeRegistry {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, int> exact_stream_eye;
    std::unordered_map<std::uint64_t, int> release_stream_eye;
    std::atomic_uint64_t last_eval_stream{0};
    std::atomic_uint64_t last_eval_ms{0};
};

inline StreamEyeRegistry& stream_eye_registry() noexcept {
    static auto* r = new StreamEyeRegistry();
    return *r;
}

inline void note_dlss_stream_eval(std::uint64_t stream) noexcept {
    if (!stream) return;
    auto& r = stream_eye_registry();
    r.last_eval_stream.store(stream, std::memory_order_release);
    r.last_eval_ms.store(GetTickCount64(), std::memory_order_release);
}

inline void report_stream_eye_exact(std::uint64_t stream, int eye) noexcept {
    if (!stream || (eye != 0 && eye != 1)) return;
    auto& r = stream_eye_registry();
    std::scoped_lock lock(r.mutex);
    r.exact_stream_eye[stream] = eye;
}

inline void report_swapchain_eye_release(int eye) noexcept {
    if (eye != 0 && eye != 1) return;
    auto& r = stream_eye_registry();
    const std::uint64_t stream = r.last_eval_stream.load(std::memory_order_acquire);
    const std::uint64_t eval_ms = r.last_eval_ms.load(std::memory_order_acquire);
    const ULONGLONG now = GetTickCount64();
    if (!stream || !eval_ms || now < eval_ms || (now - eval_ms) > 100u) return;
    std::scoped_lock lock(r.mutex);
    r.release_stream_eye[stream] = eye;
}

inline void erase_stream_eye(std::uint64_t stream) noexcept {
    if (!stream) return;
    auto& r = stream_eye_registry();
    std::scoped_lock lock(r.mutex);
    r.exact_stream_eye.erase(stream);
    r.release_stream_eye.erase(stream);
}

[[nodiscard]] inline int lookup_stream_eye(std::uint64_t stream) noexcept {
    if (!stream) return -1;
    auto& r = stream_eye_registry();
    std::scoped_lock lock(r.mutex);
    if (const auto it = r.exact_stream_eye.find(stream); it != r.exact_stream_eye.end()) {
        return it->second;
    }
    if (const auto it = r.release_stream_eye.find(stream); it != r.release_stream_eye.end()) {
        return it->second;
    }
    return -1;
}

} // namespace xrfg::foveated
