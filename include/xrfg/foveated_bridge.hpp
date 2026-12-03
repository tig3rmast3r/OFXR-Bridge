#pragma once

#include "xrfg/foveated_dlss.hpp"

#include <windows.h>

#include <atomic>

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

} // namespace xrfg::foveated
