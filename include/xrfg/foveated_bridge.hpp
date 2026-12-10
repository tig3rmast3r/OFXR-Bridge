#pragma once

#include "xrfg/foveated_dlss.hpp"

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <unordered_map>

namespace xrfg::foveated {

// RAII module reference to XR_APILAYER_OFXR_foveated.dll. Holds a temporary
// loader refcount via GetModuleHandleExW(0, ...) and releases it on scope exit,
// preventing use-after-FreeLibrary faults when the OpenXR loader unloads or
// reloads the companion layer across xrDestroyInstance / xrCreateInstance.
class ApiRef {
    HMODULE module_{nullptr};
    const ApiV1* api_{nullptr};
public:
    ApiRef() noexcept = default;
    ApiRef(HMODULE mod, const ApiV1* api) noexcept : module_(mod), api_(api) {}
    ~ApiRef() noexcept {
        if (module_) FreeLibrary(module_);
    }
    ApiRef(const ApiRef&) = delete;
    ApiRef& operator=(const ApiRef&) = delete;
    ApiRef(ApiRef&& other) noexcept
        : module_(other.module_), api_(other.api_) {
        other.module_ = nullptr;
        other.api_ = nullptr;
    }
    ApiRef& operator=(ApiRef&& other) noexcept {
        if (this != &other) {
            if (module_) FreeLibrary(module_);
            module_ = other.module_;
            api_ = other.api_;
            other.module_ = nullptr;
            other.api_ = nullptr;
        }
        return *this;
    }
    [[nodiscard]] explicit operator bool() const noexcept { return api_ != nullptr; }
    [[nodiscard]] const ApiV1* get() const noexcept { return api_; }
    [[nodiscard]] const ApiV1* operator->() const noexcept { return api_; }
};

// Safe lookup of the companion XR_APILAYER_OFXR_foveated.dll C-ABI table.
// Never loads any DLL itself: the OpenXR loader loads the companion layer when
// armed. Returns an empty ApiRef if the foveated layer is not loaded.
[[nodiscard]] inline ApiRef resolve_api() noexcept {
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(0, kFoveatedLayerDllName, &mod) || !mod) {
        return {};
    }
    const auto getter = reinterpret_cast<PFN_OFXR_GetFoveatedApiV1>(
        GetProcAddress(mod, kFoveatedApiExportName));
    if (!getter) {
        FreeLibrary(mod);
        return {};
    }
    const ApiV1* api = getter();
    if (!api || api->version != kApiVersion || api->size < sizeof(ApiV1)) {
        FreeLibrary(mod);
        return {};
    }
    return ApiRef(mod, api);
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

struct LastConfigCache {
    std::mutex mutex;
    RuntimeConfig config{};
    bool valid{};
};

inline LastConfigCache& last_config_cache() noexcept {
    static auto* c = new LastConfigCache();
    return *c;
}

inline void configure_if_loaded(const RuntimeConfig& config) noexcept {
    enabled_flag().store(config.enabled, std::memory_order_release);
    if (config.enabled) ever_enabled_flag().store(true, std::memory_order_release);
    {
        auto& c = last_config_cache();
        std::scoped_lock lock(c.mutex);
        c.config = config;
        c.valid = true;
    }
    if (const auto api = resolve_api(); api && api->configure) {
        api->configure(&config);
    }
}

// Re-push the cached RuntimeConfig into XR_APILAYER_OFXR_foveated.dll after
// xrCreateInstance succeeds, so a companion DLL unloaded and reloaded by the
// OpenXR loader across a failed throwaway instance (e.g. Star Citizen) still
// receives the active configuration without requiring a settings toggle.
inline void reapply_config_if_loaded() noexcept {
    RuntimeConfig copy{};
    {
        auto& c = last_config_cache();
        std::scoped_lock lock(c.mutex);
        if (!c.valid) return;
        copy = c.config;
    }
    if (const auto api = resolve_api(); api && api->configure) {
        api->configure(&copy);
    }
}

[[nodiscard]] inline RuntimeTelemetry query_status_if_loaded() noexcept {
    RuntimeTelemetry out{};
    if (const auto api = resolve_api(); api && api->query_status) {
        api->query_status(&out);
    }
    return out;
}

[[nodiscard]] inline bool query_eye_region_if_loaded(
    int eye_index,
    float out_disp_bounds[4],
    float out_feather_uv[2],
    bool* out_elliptical) noexcept {
    if (const auto api = resolve_api(); api && api->query_eye_region) {
        return api->query_eye_region(eye_index, out_disp_bounds, out_feather_uv, out_elliptical);
    }
    return false;
}

inline void update_projection_subimage(
    int eye_index,
    std::int32_t rect_x, std::int32_t rect_y,
    std::int32_t rect_w, std::int32_t rect_h,
    std::uint32_t eye_tex_w, std::uint32_t eye_tex_h,
    std::uint32_t eye_origin_x = 0u, std::uint32_t eye_origin_y = 0u) noexcept {
    if (const auto api = resolve_api(); api && api->update_projection_subimage) {
        api->update_projection_subimage(
            eye_index, rect_x, rect_y, rect_w, rect_h,
            eye_tex_w, eye_tex_h, eye_origin_x, eye_origin_y);
    }
}

[[nodiscard]] inline bool query_eye_optical_center_if_loaded(
    int eye_index,
    float out_uv[2]) noexcept {
    if (const auto api = resolve_api(); api && api->query_eye_optical_center) {
        return api->query_eye_optical_center(eye_index, out_uv);
    }
    return false;
}

// Process-local DLSS stream -> physical eye (0 = Left, 1 = Right) registry shared
// between OpenXR eye/guide resolution (openxr_layer / uevr_afr_osr) and the NGX
// SR evaluation boundary (ngx_guide_capture) so asymmetric XrFovf optical centers
// and canted gaze rays never swap Left and Right eye DLSS handles.
//
// Only exact guide-matched eye identities are recorded here; if a single shared
// DLSS stream is observed rendering both eye 0 and eye 1 (e.g. REFramework AFR),
// lookup_stream_eye returns -1 rather than returning the just-released eye
// (which would invert Left and Right on the next evaluation).
struct StreamEyeRegistry {
    std::mutex mutex;
    std::unordered_map<std::uint64_t, std::uint8_t> exact_stream_eye_mask;
    // Tracks recently evaluated DLSS streams + swapchain eye releases so a
    // confirmed single-handle alternating stereo game (e.g. REFramework AFR)
    // can predict the *next* eye (1 - last_released_eye) without ever touching
    // multi-handle Native Stereo titles (e.g. RE3, Stellar Blade / UEVR).
    std::unordered_map<std::uint64_t, std::uint64_t> recent_eval_ms;
    std::unordered_map<std::uint64_t, std::uint64_t> stream_eval_counts;
    std::uint64_t eval_count{};
    std::uint64_t last_eval_stream{};
    int last_released_eye{-1};
    std::uint8_t released_eye_mask{};
    std::uint64_t release_seq{};
    std::uint64_t last_predicted_release_seq{};
    int last_predicted_eye{-1};
};

inline StreamEyeRegistry& stream_eye_registry() noexcept {
    static auto* r = new StreamEyeRegistry();
    return *r;
}

inline void note_dlss_stream_eval(std::uint64_t stream) noexcept {
    if (!stream) return;
    auto& r = stream_eye_registry();
    const std::uint64_t now = GetTickCount64();
    std::scoped_lock lock(r.mutex);
    r.recent_eval_ms[stream] = now;
    ++r.stream_eval_counts[stream];
    r.last_eval_stream = stream;
    ++r.eval_count;
    // Prune streams idle for > 2000 ms so a replaced stream doesn't linger.
    for (auto it = r.recent_eval_ms.begin(); it != r.recent_eval_ms.end();) {
        if (now >= it->second && (now - it->second) > 2000u) {
            r.stream_eval_counts.erase(it->first);
            it = r.recent_eval_ms.erase(it);
        } else {
            ++it;
        }
    }
}

inline void note_swapchain_eye_release(int eye, bool known_afr = false) noexcept {
    if (eye != 0 && eye != 1) return;
    auto& r = stream_eye_registry();
    std::scoped_lock lock(r.mutex);
    r.last_released_eye = eye;
    r.released_eye_mask |= static_cast<std::uint8_t>(1u << eye);
    ++r.release_seq;
    // Known AFR mods (stock REFramework Use AFR / UEVR AFR) evaluate one eye
    // right before releasing its OpenXR swapchain. Recording the stream on both
    // real eye releases locks shared_exact=true even when OSR is off (AER mode)
    // or the engine creates multiple transient DLSS handles within 2 seconds.
    if (known_afr && r.last_eval_stream != 0u) {
        r.exact_stream_eye_mask[r.last_eval_stream] |= static_cast<std::uint8_t>(1u << eye);
    }
}

inline void report_stream_eye_exact(std::uint64_t stream, int eye) noexcept {
    if (!stream || (eye != 0 && eye != 1)) return;
    auto& r = stream_eye_registry();
    std::scoped_lock lock(r.mutex);
    r.exact_stream_eye_mask[stream] |= static_cast<std::uint8_t>(1u << eye);
}

inline void erase_stream_eye(std::uint64_t stream) noexcept {
    if (!stream) return;
    auto& r = stream_eye_registry();
    std::scoped_lock lock(r.mutex);
    r.exact_stream_eye_mask.erase(stream);
    r.recent_eval_ms.erase(stream);
    r.stream_eval_counts.erase(stream);
    if (r.last_eval_stream == stream) r.last_eval_stream = 0u;
}

[[nodiscard]] inline int lookup_stream_eye(std::uint64_t stream, bool allow_single_stream_afr = false) noexcept {
    if (!stream) return -1;
    auto& r = stream_eye_registry();
    std::scoped_lock lock(r.mutex);
    bool shared_exact = false;
    if (const auto it = r.exact_stream_eye_mask.find(stream); it != r.exact_stream_eye_mask.end()) {
        if (it->second == 1u) return 0;
        if (it->second == 2u) return 1;
        shared_exact = (it->second == 3u);
    }
    // Single-handle stereo fallback (e.g. REFramework / RE9 alternating eyes on one handle):
    // only engages when exactly 1 active DLSS stream exists (and this specific stream
    // has been evaluated >= 8 times, preventing a newly recreated dual-handle pair from
    // firing on its first handle before the sibling handle runs) or when this stream
    // was explicitly observed on both eyes, AND OpenXR has released both eye 0 and eye 1.
    // After eye E finishes releasing, the *next* evaluation is (1 - E) (un-inverted).
    // If two evaluations occur before the next release, flip from the previous predicted eye.
    const auto stream_eval_it = r.stream_eval_counts.find(stream);
    const std::uint64_t this_stream_evals =
        (stream_eval_it != r.stream_eval_counts.end()) ? stream_eval_it->second : 0u;
    if (allow_single_stream_afr && r.released_eye_mask == 3u &&
        (r.last_released_eye == 0 || r.last_released_eye == 1) &&
        (shared_exact || (r.recent_eval_ms.size() == 1u &&
                          r.recent_eval_ms.find(stream) != r.recent_eval_ms.end() &&
                          this_stream_evals >= 8u))) {
        int next_eye = 1 - r.last_released_eye;
        if (r.release_seq == r.last_predicted_release_seq &&
            (r.last_predicted_eye == 0 || r.last_predicted_eye == 1)) {
            next_eye = 1 - r.last_predicted_eye;
        }
        r.last_predicted_release_seq = r.release_seq;
        r.last_predicted_eye = next_eye;
        return next_eye;
    }
    return -1;
}

} // namespace xrfg::foveated
