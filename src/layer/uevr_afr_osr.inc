// OSR for stock UEVR's Alternating/AFR rendering method (xrfg/uevr_afr_osr.hpp).
// Included by openxr_layer.cpp inside its anonymous namespace, before the
// exported entry points that call these hooks. Its headers are included at
// the top of openxr_layer.cpp, outside that namespace.
//
// UEVR, Alternating/AFR, default synchronisation (Very Late): on its present
// thread it waits and begins one OpenXR frame, renders the left eye and
// releases it into the left eye's swapchain, renders the right eye on the next
// game frame, releases it, and ends the frame. Here, on each eye's release:
//   1. the released image is copied while UEVR still owns it;
//   2. the other eye is reconstructed from it with Full OSR, from that frame's
//      DLSS depth and vectors and the other eye's own last frame, and written
//      into the other eye's swapchain through this layer's own acquire/release;
//   3. after the first eye of a pair, the frame UEVR began is ended here with
//      the two eyes as they now are, and a new one is waited and begun, so the
//      second eye gets a frame of its own. UEVR's xrEndFrame then ends that one.
// Each game frame thus reaches the runtime with one real and one
// reconstructed eye, and the runtime paces UEVR at one game frame per display
// slot, as Luke Ross's alternate-eye rendering is paced.

// ---- UEVR's public plugin API: the eye cameras and the VR settings ----

struct UevrCameraFeed {
    std::mutex mutex;
    xrfg::UevrEyePhase phase;
    xrfg::UevrEyeCameraQueue queue;
    std::uint64_t sequence{};
    std::uint64_t views{}, unknown_eye{};
    std::atomic_bool registered{};
    std::atomic_bool viewport_draw_paired{};
    std::atomic_bool viewport_draw_seen{};
    // UEVR's latest stage-space pose query; each view computed after it was
    // rendered with it.
    std::array<xrfg::UevrXrPose, 2> last_xr{};
    std::int64_t last_xr_time{};
    bool last_xr_valid{};
    // The last stage-space pose queries with their display times.
    struct Located { std::int64_t time{}; std::array<XrPosef, 2> poses{}; };
    std::array<Located, 8> located{};
    unsigned located_next{};
    // AER Frame Gen (ofr_enabled=1, OSR off): un-freeze Eye 1's stick yaw/pitch
    // and pace Eye 1 halfway through the pair period so both eyes advance 50/50.
    std::atomic_bool aer_yaw_active{};
    std::atomic_bool aer_decoupled_pitch{};
    std::atomic_int aer_sync_mode{-1};
    std::atomic_int64_t aer_half_pair_ns{};
    unsigned last_post_eye{2};
    std::uint64_t last_post_eye_frame{};
    xrfg::UevrAerPairYaw aer_yaw;
};
UevrCameraFeed& uevr_camera_feed() {
    static UevrCameraFeed feed;
    return feed;
}

thread_local std::array<double, 3> t_uevr_base_location{};
thread_local std::array<double, 3> t_uevr_base_rotation{};
thread_local bool t_uevr_base_valid{};
struct UevrGameYaw {
    std::array<double, 3> rotation{}, orbit_target{};
    std::optional<bool> pawn_airborne;
    double yaw{};
    std::uintptr_t camera{}, orbit_target_id{};
    std::uint64_t frame{};
    ULONGLONG ticks{};
    bool valid{}, rotation_valid{}, orbit_target_valid{};
};
thread_local UevrGameYaw t_uevr_game_yaw{};
struct UevrGameFrame { std::uint64_t serial{}; ULONGLONG ticks{}; bool sample_orbit_target{}; };
thread_local UevrGameFrame t_uevr_game_frame{};
thread_local std::chrono::steady_clock::time_point t_uevr_draw_started{};
thread_local std::chrono::steady_clock::time_point t_uevr_post_wake_time{};
thread_local xrfg::UevrAerHalfPairPacer t_uevr_aer_pacer{};
thread_local bool t_uevr_post_wake_valid{};
thread_local bool t_uevr_draw_is_eye0{};
thread_local unsigned t_uevr_viewport_draw_depth{};

void uevr_high_res_sleep_until(std::chrono::steady_clock::time_point target) noexcept {
    auto now = std::chrono::steady_clock::now();
    if (now >= target) return;
    struct Timer {
        HANDLE handle{};
        Timer() noexcept {
            handle = CreateWaitableTimerExW(nullptr, nullptr,
                CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        }
        ~Timer() { if (handle) CloseHandle(handle); }
    };
    thread_local Timer timer;
    while (true) {
        now = std::chrono::steady_clock::now();
        const auto remaining_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(target - now).count();
        if (remaining_ns <= 0) break;
        if (timer.handle && remaining_ns > 500'000) {
            LARGE_INTEGER due{};
            due.QuadPart = -((remaining_ns - 250'000) / 100);
            if (due.QuadPart < 0 && SetWaitableTimer(timer.handle, &due, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(timer.handle, 50);
                continue;
            }
        }
        if (remaining_ns > 2'000'000) Sleep(1);
        else YieldProcessor();
    }
}

const UEVR_PluginInitializeParam* uevr_api() noexcept {
    const auto module = GetModuleHandleW(L"UEVRBackend.dll");
    if (!module) return nullptr;
    const auto* api = reinterpret_cast<const UEVR_PluginInitializeParam*>(
        GetProcAddress(module, "g_plugin_initialize_param"));
    if (!api || !api->version || api->version->major != 2) return nullptr;
    return api;
}

#include "uevr_stock_bootstrap.inc"

// Both const Unreal getters return one POD triple: pitch/yaw/roll or X/Y/Z.
// Validate the function's entire parameter buffer before invoking it. A getter
// that leaves its output untouched must not become a valid origin or angle.
std::optional<std::array<double, 3>> uevr_read_triple(const UEVR_SDKData& sdk,
    UEVR_UObjectHandle object, const wchar_t* name) {
    if (!object) return {};
    const auto klass = sdk.uobject->get_class(object);
    if (!klass) return {};
    const auto function = sdk.ustruct->find_function(reinterpret_cast<UEVR_UStructHandle>(klass), name);
    if (!function) return {};
    const auto type = reinterpret_cast<UEVR_UStructHandle>(function);
    const auto result = sdk.ustruct->find_property(type, L"ReturnValue");
    const auto bytes = sdk.ustruct->get_properties_size(type);
    using Floats = std::array<float, 3>;
    using Doubles = std::array<double, 3>;
    static_assert(sizeof(Floats) == sizeof(UEVR_Rotatorf) && sizeof(Floats) == sizeof(UEVR_Vector3f));
    static_assert(sizeof(Doubles) == sizeof(UEVR_Rotatord) && sizeof(Doubles) == sizeof(UEVR_Vector3d));
    if (!result || !sdk.fproperty->is_return_param(result) || sdk.fproperty->get_offset(result) != 0 ||
        (bytes != sizeof(Floats) && bytes != sizeof(Doubles))) return {};
    alignas(16) std::array<std::byte, sizeof(Doubles)> parameters;
    parameters.fill(std::byte{0xff}); // NaN for both float and double.
    sdk.uobject->process_event(object, function, parameters.data());
    if (bytes == sizeof(Doubles)) {
        Doubles values{};
        std::memcpy(values.data(), parameters.data(), sizeof(values));
        return values;
    }
    Floats values{};
    std::memcpy(values.data(), parameters.data(), sizeof(values));
    return Doubles{values[0], values[1], values[2]};
}

bool uevr_property_has_type(const UEVR_SDKData& sdk, UEVR_FPropertyHandle property, std::wstring_view expected) {
    if (!property) return false;
    const auto type = sdk.ffield->get_class(reinterpret_cast<UEVR_FFieldHandle>(property));
    const auto name = type ? sdk.ffield_class->get_fname(type) : nullptr;
    if (!name) return false;
    std::array<wchar_t, 32> text{};
    sdk.fname->to_string(name, text.data(), static_cast<unsigned>(text.size() - 1));
    return expected == text.data();
}

std::optional<bool> uevr_read_bool_getter(const UEVR_SDKData& sdk, UEVR_UObjectHandle object,
    UEVR_UStructHandle object_type, const wchar_t* name) {
    const auto function = sdk.ustruct->find_function(object_type, name);
    if (!function) return {};
    const auto type = reinterpret_cast<UEVR_UStructHandle>(function);
    const auto result = sdk.ustruct->find_property(type, L"ReturnValue");
    if (sdk.ustruct->get_properties_size(type) != 1 || !uevr_property_has_type(sdk, result, L"BoolProperty") ||
        !sdk.fproperty->is_return_param(result) || sdk.fproperty->get_offset(result) != 0) return {};
    std::uint8_t value = 0xff;
    sdk.uobject->process_event(object, function, &value);
    if (value > 1) return {};
    return value != 0;
}

// Sample stock CharacterMovement on the very pawn whose position was read.
// Flying, swimming and custom movement can report false for both getters.
std::optional<bool> uevr_pawn_airborne(const UEVR_SDKData& sdk, UEVR_UObjectHandle pawn) {
    if (!sdk.uobject->get_property_data || !sdk.ffield || !sdk.ffield->get_class ||
        !sdk.ffield_class || !sdk.ffield_class->get_fname || !sdk.fname || !sdk.fname->to_string) return {};
    const auto pawn_type = reinterpret_cast<UEVR_UStructHandle>(sdk.uobject->get_class(pawn));
    if (!pawn_type || !uevr_property_has_type(sdk, sdk.ustruct->find_property(pawn_type, L"CharacterMovement"),
        L"ObjectProperty")) return {};
    const auto component_storage = sdk.uobject->get_property_data(pawn, L"CharacterMovement");
    UEVR_UObjectHandle component{};
    if (component_storage) std::memcpy(&component, component_storage, sizeof(component));
    // A tagged engine object handle is not a resolved UObject pointer.
    if (!component || reinterpret_cast<std::uintptr_t>(component) % alignof(void*) != 0) return {};
    const auto component_type = reinterpret_cast<UEVR_UStructHandle>(sdk.uobject->get_class(component));
    if (!component_type) return {};
    const auto falling = uevr_read_bool_getter(sdk, component, component_type, L"IsFalling");
    if (!falling || *falling) return falling;
    if (uevr_read_bool_getter(sdk, component, component_type, L"IsMovingOnGround") == true) return false;
    return {};
}

UevrGameYaw uevr_read_game_yaw(const UEVR_PluginInitializeParam* api, bool sample_orbit_target = false) noexcept {
    UevrGameYaw out{};
    if (!api || !api->sdk) return out;
    const auto* sdk = api->sdk;
    if (!sdk->functions || !sdk->uobject || !sdk->uobject->get_class || !sdk->uobject->process_event ||
        !sdk->ustruct || !sdk->ustruct->find_function || !sdk->ustruct->find_property ||
        !sdk->ustruct->get_properties_size || !sdk->fproperty || !sdk->fproperty->get_offset ||
        !sdk->fproperty->is_return_param) return out;
    try {
        if (sdk->functions->get_player_controller && sdk->uobject->get_property_data) {
            const auto player = sdk->functions->get_player_controller(0);
            const auto property = player ? sdk->uobject->get_property_data(player, L"PlayerCameraManager") : nullptr;
            UEVR_UObjectHandle manager{};
            if (property) std::memcpy(&manager, property, sizeof(manager));
            if (const auto rotation = uevr_read_triple(*sdk, manager, L"GetCameraRotation")) {
                const auto angle = [](double value) { return std::isfinite(value) && std::abs(value) <= 36'000; };
                out.rotation = *rotation;
                out.rotation_valid = std::all_of(rotation->begin(), rotation->end(), angle);
                out.yaw = (*rotation)[1];
                out.valid = angle(out.yaw);
                out.camera = reinterpret_cast<std::uintptr_t>(manager);
            }
        }
    } catch (...) {}
    if (sample_orbit_target && sdk->functions->get_local_pawn) {
        try {
            const auto pawn = sdk->functions->get_local_pawn(0);
            if (const auto location = uevr_read_triple(*sdk, pawn, L"K2_GetActorLocation")) {
                if (std::all_of(location->begin(), location->end(), [](double value) { return std::isfinite(value); })) {
                    out.orbit_target = *location;
                    out.orbit_target_id = reinterpret_cast<std::uintptr_t>(pawn);
                    out.orbit_target_valid = true;
                    out.pawn_airborne = uevr_pawn_airborne(*sdk, pawn);
                }
            }
        } catch (...) {}
    }
    return out;
}

void uevr_pre_viewport_draw(UEVR_UGameViewportClientHandle viewport, UEVR_FViewportHandle, UEVR_FCanvasHandle) {
    ++t_uevr_viewport_draw_depth;
    uevr_camera_feed().viewport_draw_seen.store(true, std::memory_order_release);
    const auto now_tp = std::chrono::steady_clock::now();
    const bool aer_yaw_active = uevr_camera_feed().aer_yaw_active.load(std::memory_order_relaxed);
    if (!aer_yaw_active) {
        t_uevr_aer_pacer.reset();
        t_uevr_post_wake_valid = false;
    } else if (t_uevr_post_wake_valid) {
        const auto gap_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now_tp - t_uevr_post_wake_time).count();
        const auto half_ns = uevr_camera_feed().aer_half_pair_ns.load(std::memory_order_acquire);
        t_uevr_aer_pacer.observe_wake_to_draw(gap_ns, half_ns);
        t_uevr_post_wake_valid = false;
    }
    t_uevr_draw_started = now_tp;
    t_uevr_draw_is_eye0 = false;
    uevr_stock_bootstrap::before_draw(viewport);
    static std::atomic_uint64_t next_frame{};
    t_uevr_game_yaw = {};
    t_uevr_game_frame = {};
    const bool osr_active = xrfg::autonomous::uevr_osr_attached.load(std::memory_order_relaxed);
    if (!osr_active && !aer_yaw_active) return;
    const auto control = xrfg::embedded::snapshot();
    const bool standalone_osr = osr_active && !control.desired.enabled;
    if (!standalone_osr && (!control.desired.enabled || (!aer_yaw_active && !control.desired.hybrid))) return;
    t_uevr_game_frame = {++next_frame, GetTickCount64(), standalone_osr};
}

void uevr_post_viewport_draw(UEVR_UGameViewportClientHandle viewport, UEVR_FViewportHandle fviewport, UEVR_FCanvasHandle canvas) {
    if (t_uevr_viewport_draw_depth > 0) --t_uevr_viewport_draw_depth;
    const bool bootstrap_pulsed = uevr_stock_bootstrap::draw.pulse;
    uevr_stock_bootstrap::after_draw(viewport, fviewport, canvas);
    t_uevr_game_frame = {};
    t_uevr_game_yaw = {};
    if (!bootstrap_pulsed && t_uevr_draw_is_eye0 &&
        !xrfg::autonomous::uevr_osr_attached.load(std::memory_order_relaxed)) {
        t_uevr_draw_is_eye0 = false;
        auto& feed = uevr_camera_feed();
        if (!feed.aer_yaw_active.load(std::memory_order_acquire)) return;
        const auto half_ns = feed.aer_half_pair_ns.load(std::memory_order_acquire);
        if (half_ns >= 4'000'000 && half_ns <= 40'000'000) {
            const auto desired_ns = t_uevr_aer_pacer.desired_wait_from_draw_start_ns(half_ns);
            const auto target = t_uevr_draw_started + std::chrono::nanoseconds(desired_ns);
            const auto before_wait = std::chrono::steady_clock::now();
            uevr_high_res_sleep_until(target);
            const auto after_wait = std::chrono::steady_clock::now();
            t_uevr_post_wake_time = after_wait;
            t_uevr_post_wake_valid = true;
            const auto waited_us = std::chrono::duration_cast<std::chrono::microseconds>(after_wait - before_wait).count();
            // 1425: Eye 0 -> Eye 1 half-pair pacing wait; result = waited us,
            // b = half-pair target us, c = measured post-wake -> pre-draw tick overhead us.
            xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage,
                waited_us, 1425, static_cast<std::uint64_t>(half_ns / 1000),
                static_cast<std::uint64_t>(t_uevr_aer_pacer.tick_overhead_ns() / 1000));
        }
    } else {
        t_uevr_draw_is_eye0 = false;
    }
}

void uevr_sample_game_yaw(const UEVR_PluginInitializeParam* api) noexcept {
    const auto now = GetTickCount64();
    if (!t_uevr_game_frame.serial || now < t_uevr_game_frame.ticks ||
        now - t_uevr_game_frame.ticks > 200) {
        t_uevr_game_yaw = {};
        return;
    }
    if (t_uevr_game_yaw.frame == t_uevr_game_frame.serial) return;
    const auto started = std::chrono::steady_clock::now();
    t_uevr_game_yaw = uevr_read_game_yaw(api, t_uevr_game_frame.sample_orbit_target);
    t_uevr_game_yaw.frame = t_uevr_game_frame.serial;
    t_uevr_game_yaw.ticks = now;
    // 1423: getter availability, its CPU microseconds and viewport serial.
    xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage,
        t_uevr_game_yaw.valid ? 1 : 0, 1423,
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count(),
        t_uevr_game_yaw.frame);
}

std::array<double, 3> uevr_location(const UEVR_Vector3f* position, bool is_double) noexcept {
    if (is_double) {
        const auto* d = reinterpret_cast<const UEVR_Vector3d*>(position);
        return {d->x, d->y, d->z};
    }
    return {position->x, position->y, position->z};
}

void uevr_pre_view_offset(UEVR_StereoRenderingDeviceHandle, int, float, UEVR_Vector3f* position,
    UEVR_Rotatorf* rotation, bool is_double) {
    // Stock bootstrap constructs a second view that UEVR removes before
    // rendering. It must not become the next real colour's camera receipt.
    if(uevr_stock_bootstrap::draw.overrode && uevr_stock_bootstrap::draw.camera_kept) {
        t_uevr_base_valid=false;return;
    }
    auto& feed = uevr_camera_feed();
    if (!xrfg::uevr_accept_view_offset_call(
            feed.viewport_draw_paired.load(std::memory_order_acquire),
            feed.viewport_draw_seen.load(std::memory_order_acquire),
            t_uevr_viewport_draw_depth)) {
        t_uevr_base_valid = false;
        return;
    }
    if (!position || !rotation) return;
    // Sample after this frame's viewpoint has been computed, rather than
    // possibly reading last frame's cache at the start of Draw. The TLS Draw
    // stamp restricts Unreal object access to the same game thread.
    uevr_sample_game_yaw(uevr_api());
    t_uevr_base_location = uevr_location(position, is_double);
    if (is_double) {
        const auto* r = reinterpret_cast<const UEVR_Rotatord*>(rotation);
        t_uevr_base_rotation = {r->pitch, r->yaw, r->roll};
    } else {
        t_uevr_base_rotation = {rotation->pitch, rotation->yaw, rotation->roll};
    }
    if (feed.aer_yaw_active.load(std::memory_order_acquire) &&
        !xrfg::autonomous::uevr_osr_attached.load(std::memory_order_relaxed)) {
        xrfg::UevrAerPairYaw::Decision decision{};
        const bool decoupled_pitch = feed.aer_decoupled_pitch.load(std::memory_order_acquire);
        const bool late_sync = feed.aer_sync_mode.load(std::memory_order_acquire) == xrfg::kUevrSynchronizationLate;
        {
            std::scoped_lock lock(feed.mutex);
            const unsigned prev_eye = (feed.last_post_eye <= 1u && t_uevr_game_frame.serial > 0 &&
                feed.last_post_eye_frame + 1 == t_uevr_game_frame.serial) ? feed.last_post_eye : 2u;
            decision = feed.aer_yaw.observe(t_uevr_base_rotation[1], feed.last_xr_time, feed.last_xr_valid,
                t_uevr_game_yaw.yaw, t_uevr_game_yaw.camera, t_uevr_game_yaw.frame, t_uevr_game_yaw.valid,
                t_uevr_base_rotation[0], t_uevr_game_yaw.rotation[0], t_uevr_game_yaw.rotation_valid, decoupled_pitch,
                late_sync, prev_eye);
        }
        if ((decision.status & 32u) != 0) {
            t_uevr_draw_is_eye0 = true;
        }
        if (decision.apply || decision.apply_pitch) {
            if (is_double) {
                auto* r = reinterpret_cast<UEVR_Rotatord*>(rotation);
                if (decision.apply) r->yaw += decision.delta;
                if (decision.apply_pitch) r->pitch += decision.delta_pitch;
            } else {
                if (decision.apply) rotation->yaw = static_cast<float>(static_cast<double>(rotation->yaw) + decision.delta);
                if (decision.apply_pitch) rotation->pitch = static_cast<float>(static_cast<double>(rotation->pitch) + decision.delta_pitch);
            }
        }
        const auto bits = [](float v) {
            std::uint32_t b{};
            std::memcpy(&b, &v, sizeof(b));
            return static_cast<std::uint64_t>(b);
        };
        // 1424: AER second-eye stick yaw un-freeze; result = status bits
        // (1 second eye, 2 base held, 4 qualified, 8 applied, 16 repeat);
        // b = base_yaw << 32 | delta (float bits); c = game_yaw << 32 | frame << 8 | matches.
        xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage,
            static_cast<std::int64_t>(decision.status), 1424,
            (bits(static_cast<float>(t_uevr_base_rotation[1])) << 32) | bits(static_cast<float>(decision.delta)),
            (bits(static_cast<float>(t_uevr_game_yaw.yaw)) << 32) |
                ((t_uevr_game_yaw.frame & 0xffffffULL) << 8) | (decision.matches & 0xffULL));
    }
    t_uevr_base_valid = true;
}

void uevr_post_view_offset(UEVR_StereoRenderingDeviceHandle, int, float world_to_meters,
    UEVR_Vector3f* position, UEVR_Rotatorf* rotation, bool is_double) {
    if (!position || !rotation || !t_uevr_base_valid) return;
    t_uevr_base_valid = false;
    try {
        xrfg::UevrEyeCamera camera{};
        camera.location = uevr_location(position, is_double);
        camera.base_location = t_uevr_base_location;
        camera.base_rotation = t_uevr_base_rotation;
        if (is_double) {
            const auto* r = reinterpret_cast<const UEVR_Rotatord*>(rotation);
            camera.rotation = {r->pitch, r->yaw, r->roll};
        } else {
            camera.rotation = {rotation->pitch, rotation->yaw, rotation->roll};
        }
        camera.world_to_meters = world_to_meters;
        camera.ticks = GetTickCount64();
        if (t_uevr_game_yaw.frame && camera.ticks >= t_uevr_game_yaw.ticks &&
            camera.ticks - t_uevr_game_yaw.ticks <= 200) {
            camera.game_yaw = t_uevr_game_yaw.yaw;
            camera.game_camera = t_uevr_game_yaw.camera;
            camera.game_frame = t_uevr_game_yaw.frame;
            camera.game_yaw_valid = t_uevr_game_yaw.valid;
            camera.game_rotation = t_uevr_game_yaw.rotation;
            camera.game_rotation_valid = t_uevr_game_yaw.rotation_valid;
            camera.orbit_target = t_uevr_game_yaw.orbit_target;
            camera.orbit_target_id = t_uevr_game_yaw.orbit_target_id;
            camera.orbit_target_valid = t_uevr_game_yaw.orbit_target_valid;
            camera.pawn_airborne = t_uevr_game_yaw.pawn_airborne;
        }
        for (const double v : camera.location) if (!std::isfinite(v)) return;
        for (const double v : camera.rotation) if (!std::isfinite(v)) return;
        auto& feed = uevr_camera_feed();
        std::scoped_lock lock(feed.mutex);
        camera.sequence = ++feed.sequence;
        camera.xr_eyes = feed.last_xr;
        camera.xr_time = feed.last_xr_time;
        camera.xr_valid = feed.last_xr_valid;
        ++feed.views;
        // Half the smallest plausible separation (50 mm at 1 unit per metre
        // is 0.05; UE titles use about 100 units per metre).
        const float min_separation = std::max(0.02F, world_to_meters * 0.02F);
        const auto eye = feed.phase.observe(camera, min_separation);
        if (t_uevr_game_frame.serial > 0) {
            feed.last_post_eye = eye.value_or(2u);
            feed.last_post_eye_frame = t_uevr_game_frame.serial;
        }
        feed.queue.push(camera, eye.value_or(2));
        if(uevr_stock_bootstrap::draw.overrode)uevr_stock_bootstrap::draw.camera_kept=true;
        if (!eye) ++feed.unknown_eye;
    } catch (...) {
    }
}

// Registers the two stereo view callbacks once. They are UEVR's documented
// plugin callbacks; registering from outside a plugin DLL is the same call.
bool uevr_register_camera_feed() noexcept {
    auto& feed = uevr_camera_feed();
    if (feed.registered.load(std::memory_order_acquire)) return true;
    const auto* api = uevr_api();
    if (!api || !api->sdk || !api->sdk->callbacks ||
        !api->sdk->callbacks->on_pre_calculate_stereo_view_offset ||
        !api->sdk->callbacks->on_post_calculate_stereo_view_offset) return false;
    bool expected = false;
    if (!feed.registered.compare_exchange_strong(expected, true)) return true;
    const bool pre = api->sdk->callbacks->on_pre_calculate_stereo_view_offset(&uevr_pre_view_offset);
    const bool post = api->sdk->callbacks->on_post_calculate_stereo_view_offset(&uevr_post_view_offset);
    const bool game_camera = api->sdk->callbacks->on_pre_viewport_client_draw &&
        api->sdk->callbacks->on_pre_viewport_client_draw(&uevr_pre_viewport_draw);
    const bool end = api->sdk->callbacks->on_post_viewport_client_draw &&
        api->sdk->callbacks->on_post_viewport_client_draw(&uevr_post_viewport_draw);
    feed.viewport_draw_paired.store(game_camera && end, std::memory_order_release);
    if(uevr_stock_bootstrap::state().installed.load(std::memory_order_acquire)) {
        uevr_stock_bootstrap::state().callbacks_ready.store(pre && post && game_camera && end,std::memory_order_release);
    }
    xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage,
        (pre ? 1 : 0) | (post ? 2 : 0) | (game_camera ? 4 : 0) | (end ? 8 : 0), 1405, api->version->minor, 0);
    return pre && post;
}

// Rounding bias, in display periods, when snapping a frame's predicted
// display time to the native slot grid (see uevr_afr_reconstruct): 0.4 made
// the snapped slot the frame's real one for 98.6% of 2489 frames (0.0: 95.3%,
// 0.5: 97.6%, 0.7: 55.7%; Dead Island 2, 2026-11-02).
constexpr double kUevrSlotSnapBias = 0.4;
// Largest turn of a pair's second frame onto its first frame's world; more is
// a cut or a teleport, not UEVR's per-frame head turn.
constexpr double kUevrPairTurnLimitDegrees = 10.0;

struct UevrModSettings {
    bool valid{};
    int rendering_method{-1};
    int synchronization{-1};
    bool ghosting_fix{};
    bool decoupled_pitch{};
    unsigned bootstrap_reasons{64};
    float world_scale{1.0F};
};

UevrModSettings uevr_mod_settings() noexcept {
    static std::mutex mutex;
    static UevrModSettings cached{};
    static ULONGLONG next{};
    std::scoped_lock lock(mutex);
    const auto now = GetTickCount64();
    if (now < next) return cached;
    next = now + 1000;
    const auto* api = uevr_api();
    UevrModSettings s{};
    if (api && api->vr && api->vr->get_mod_value) {
        const auto read = [&](const char* key) {
            char value[64]{};
            api->vr->get_mod_value(key, value, sizeof(value) - 1);
            return std::string(value);
        };
        try {
            const auto method = read("VR_RenderingMethod");
            const auto ghosting = read("VR_GhostingFix");
            const auto synchronization = read("VR_SynchronizationMode");
            const auto scale = read("VR_WorldScale");
            s.valid = !method.empty();
            s.rendering_method = method.empty() ? -1 : std::atoi(method.c_str());
            s.ghosting_fix = ghosting == "true" || ghosting == "1";
            s.decoupled_pitch = api->vr->is_decoupled_pitch_enabled ? api->vr->is_decoupled_pitch_enabled() : false;
            s.synchronization = synchronization.empty() ? -1 : std::atoi(synchronization.c_str());
            s.bootstrap_reasons = xrfg::uevr_stock_bootstrap_setting_reasons(read);
            const float parsed = scale.empty() ? 1.0F : static_cast<float>(std::atof(scale.c_str()));
            s.world_scale = std::isfinite(parsed) && parsed > 0.0F ? parsed : 1.0F;
        } catch (...) {
            s = {};
        }
    }
    cached = s;
    return cached;
}

bool uevr_reports_aer() noexcept {
    const auto settings=uevr_mod_settings();
    return settings.valid && settings.rendering_method==xrfg::kUevrRenderingMethodAlternating;
}

// ---- Per session ----

// Marks this layer's own frame and swapchain calls for the hooks above.
struct UevrInsideScope {
    bool& inside;
    std::atomic_bool& atomic_inside;
    UevrInsideScope(bool& flag, std::atomic_bool& atomic_flag) noexcept
        : inside(flag), atomic_inside(atomic_flag) {
        inside = true;
        atomic_inside.store(true, std::memory_order_release);
    }
    ~UevrInsideScope() {
        atomic_inside.store(false, std::memory_order_release);
        inside = false;
    }
};

struct UevrCachedLayer {
    XrStructureType type{};
    XrCompositionLayerProjection projection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    std::vector<XrCompositionLayerProjectionView> views;
    XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
    XrCompositionLayerCylinderKHR cylinder{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
};

struct UevrAfrOsrState {
    std::mutex mutex;
    // UEVR's last xrEndFrame: the eye swapchains and every layer, so an
    // inserted frame can submit the same composition.
    bool layout{};
    std::array<XrSwapchain, 2> eye_swapchain{};
    std::size_t eye_layer{};
    XrSpace space{XR_NULL_HANDLE};
    std::array<XrFovf, 2> fov{};
    std::array<XrPosef, 2> submitted_pose{};
    std::array<XrRect2Di, 2> rect{};
    // The pose the last reconstructed source eye was rendered with: the
    // inserted frame carries it.
    std::array<XrPosef, 2> frame_pose{};
    bool frame_pose_valid{};
    XrTime frame_time{};  // the display time frame_pose was located for
    XrTime second_time{}; // the same for the pair's second frame
    // The pose the pair's second eye was rendered with: UEVR's own frame carries it.
    std::array<XrPosef, 2> second_pose{};
    bool second_pose_valid{};
    std::array<std::uint32_t, 2> image_width{}, image_height{};
    std::uint32_t off_reasons{0xffffffffu};
    XrEnvironmentBlendMode blend{XR_ENVIRONMENT_BLEND_MODE_OPAQUE};
    std::vector<UevrCachedLayer> layers;
    // UEVR's own pose query for the eyes it renders, from any thread.
    std::mutex pose_mutex;
    std::array<XrPosef, 2> located_pose{};
    bool located{};
    std::atomic<XrSpace> located_space{XR_NULL_HANDLE};
    // UEVR's display time from its own xrWaitFrame; and, once a frame was
    // inserted, the time of the frame UEVR's next xrEndFrame closes.
    XrTime application_display_time{};
    XrDuration display_period{};
    std::optional<XrTime> rewrite_display_time;
    unsigned eye_releases{};
    bool pair_reconstructed{};
    bool inside{}; // our own frame calls and swapchain cycles
    std::atomic_bool inside_flag{};
    bool active{};
    bool aer_yaw_active{};
    std::uint64_t last_publication{};
    std::uint64_t source_generation{1};
    std::uint64_t last_camera_sequence{};
    std::array<std::uint64_t, 2> used_source_serial{};
    struct SourceIdentity { XrSwapchain swapchain{}; std::uint64_t stream{}, epoch{}; };
    std::array<SourceIdentity, 2> source_identity{};
    // OSR's guide for the real eye of the frame being released, bound once
    // UEVR's own release has bound the game's.
    std::shared_ptr<const xrfg::DlssMotionVectorSet> source_guide;
    // Eye-aligned OSR guide handed to Post-Tonemap NR during the destination
    // and source swapchain releases so NR never consumes the opposite eye's
    // raw unwarped DLSS depth/motion vectors.
    mutable std::mutex nr_guide_mutex;
    XrSwapchain nr_guide_swapchain{XR_NULL_HANDLE};
    bool nr_guide_forbid_raw_fallback{};
    std::shared_ptr<const xrfg::DlssMotionVectorFrame> nr_guide;
    unsigned last_physical{2}; // physical eye of the last reconstructed source
    unsigned reconstructed_eye{2}; // the eye whose frame was built before its release
    // UEVR's engine yaw per pair (held for the pair's second frame) and its
    // last step a stick turned; the head's and UEVR's added yaw at the pair's
    // first frame, to tell the two apart.
    double pair_yaw{}, pair_yaw_step{};
    bool pair_yaw_valid{};
    double pair_head_yaw{}, pair_added_yaw{};
    bool pair_head_valid{};
    double pair_game_yaw{}, game_yaw_offset{}, pair_slot_yaw{}, game_yaw_delta{};
    std::uintptr_t game_camera{};
    std::uint64_t pair_game_frame{};
    unsigned game_yaw_matches{}, game_yaw_motion_checks{}, game_yaw_head_independent_checks{}, game_yaw_status{};
    bool pair_game_valid{};
    xrfg::UevrHeldCamera held_camera;
    xrfg::UevrFollowedJump followed_jump;
    // The pair's first frame: its camera and the head pose it was rendered
    // for, which the second frame must agree with.
    xrfg::UevrMatrix pair_view{};
    xrfg::UevrXrPose pair_pose{};
    std::int64_t pair_pose_time{};
    bool pair_view_valid{};
    // Source capture taken before UEVR's release.
    std::optional<unsigned> captured_eye;
    std::array<double, 3> origin{};
    bool origin_valid{};
    bool reset_pending{true};
    ULONGLONG reconstructed_at{};
    ULONGLONG next_report{};
    std::uint64_t reconstructions{}, refusals{}, inserted{};
    xrfg::UevrOsrRenderer renderer;
    ~UevrAfrOsrState() {
        if (aer_yaw_active) {
            auto& feed = uevr_camera_feed();
            feed.aer_yaw_active.store(false, std::memory_order_release);
            feed.aer_sync_mode.store(-1, std::memory_order_release);
            feed.aer_half_pair_ns.store(0, std::memory_order_release);
            std::scoped_lock lock(feed.mutex);
            feed.last_post_eye = 2;
            feed.last_post_eye_frame = 0;
            feed.aer_yaw.reset();
        }
    }
};

// One release owns these observations and its exact private colour capture.
// Reconstruction must never take another camera or resolve a newer guide.
struct UevrAfrSource {
    XrSwapchain swapchain{};
    unsigned eye{}, image_index{}, physical_eye{};
    std::uint64_t generation{};
    Microsoft::WRL::ComPtr<ID3D12Resource> application_image;
    xrfg::UevrOsrSource pixels;
    std::shared_ptr<const xrfg::DlssMotionVectorFrame> guide;
    std::optional<xrfg::UevrEyeCamera> camera;
    std::optional<std::pair<std::int64_t, std::array<XrPosef, 2>>> pair_pose;
    xrfg::UevrXrPose newest_xr{};
    std::int64_t newest_xr_time{};
    std::size_t queued_before{};
    std::int64_t front_offset_us{INT32_MIN};
    bool fresh_guide{};
    HRESULT result{E_FAIL};
};

void uevr_afr_source_gap(UevrAfrOsrState& afr) noexcept {
    afr.reset_pending = true;
    afr.pair_view_valid = afr.pair_yaw_valid = afr.pair_head_valid = false;
    afr.pair_game_valid = false;
    afr.game_yaw_matches = afr.game_yaw_motion_checks = afr.game_yaw_head_independent_checks = 0;
    afr.held_camera = {};
}

void uevr_afr_reset_sources(UevrAfrOsrState& afr) {
    uevr_afr_source_gap(afr);
    ++afr.source_generation;
    afr.source_identity = {};
    afr.last_camera_sequence = 0;
    afr.frame_pose_valid = afr.second_pose_valid = afr.pair_reconstructed = false;
    auto& feed = uevr_camera_feed();
    std::scoped_lock lock(feed.mutex);
    feed.queue.clear();
    feed.phase.reset();
    feed.last_xr_valid = false;
    feed.located = {};
    feed.last_post_eye = 2;
    feed.last_post_eye_frame = 0;
    feed.aer_yaw.reset();
}

std::shared_ptr<UevrAfrOsrState> make_uevr_afr_osr_state() noexcept {
    uevr_stock_bootstrap::install();
    try { return std::make_shared<UevrAfrOsrState>(); } catch (...) { return {}; }
}

UevrAfrOsrState* uevr_afr_state(SessionState& session) { return session.uevr_afr.get(); }

bool uevr_afr_inside(const SessionState& session) noexcept {
    const auto* afr = session.uevr_afr.get();
    return afr && afr->inside_flag.load(std::memory_order_acquire);
}

bool uevr_afr_nr_guide(const SessionState& session, XrSwapchain swapchain,
    std::shared_ptr<const xrfg::DlssMotionVectorFrame>& out_guide,
    bool& forbid_raw_fallback) noexcept {
    const auto* afr = session.uevr_afr.get();
    if (!afr || swapchain == XR_NULL_HANDLE) return false;
    std::scoped_lock lock(afr->nr_guide_mutex);
    if (afr->nr_guide_swapchain != swapchain) return false;
    forbid_raw_fallback = afr->nr_guide_forbid_raw_fallback;
    if (afr->nr_guide && afr->nr_guide->depth && afr->nr_guide->motion_vectors) {
        out_guide = afr->nr_guide;
    } else {
        out_guide.reset();
    }
    return true;
}

bool uevr_afr_osr_overlay_active(const SessionState& session) noexcept {
    const auto* afr = session.uevr_afr.get();
    return afr && afr->active && afr->reconstructed_at && GetTickCount64() - afr->reconstructed_at < 500;
}

bool uevr_afr_osr_wanted(const SessionState& session) noexcept {
    if (!session.uevr_afr || session.luke_afw_enabled ||
        session.graphics_binding != SessionGraphicsBinding::d3d12 ||
        session.d3d11_bridge || session.vulkan_bridge || !session.d3d12_device || !session.d3d12_queue) return false;
    const auto afw = xrfg::embedded::afw_snapshot().desired;
    return !(afw.ofr&&xrfg::embedded::snapshot().desired.enabled) && afw.mode != 0 && afw.osr == static_cast<int>(xrfg::OsrReconstruction::full);
}

// UEVR's xrEndFrame as it must reach the layer: owned copies of what changed.
struct UevrEndFrameRewrite {
    bool discard{};
    XrFrameEndInfo info{XR_TYPE_FRAME_END_INFO};
    std::vector<const XrCompositionLayerBaseHeader*> layers;
    std::deque<XrCompositionLayerProjection> projections;
    std::deque<std::vector<XrCompositionLayerProjectionView>> views;
};

float uevr_angle_degrees(const XrQuaternionf& a, const XrQuaternionf& b) noexcept {
    const float dot = std::abs(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w);
    return 2.0F * std::acos(std::min(1.0F, dot)) * 57.29578F;
}

bool uevr_afr_uses_direct_content_time(SessionState& session) noexcept {
    if (!session.private_runtime || session.menu_enabled) return false;
    std::scoped_lock presenter_lock(session.presenter_mutex);
    return !(session.presenter_active && !session.presenter_stop_requested);
}

// Called with UEVR's xrEndFrame before the layer handles it. Records the
// composition and decides whether OSR runs. When a frame was inserted for the
// pair's first eye, this frame carries the display time of the frame begun for
// it; when its second eye was reconstructed, both views carry the pose that eye
// was rendered with (UEVR submits the pose of its submit state, which need not
// be that one). Returns true when out replaces UEVR's frame.
bool uevr_afr_observe_end_frame(SessionState& session, const XrFrameEndInfo* info, UevrEndFrameRewrite& out) {
    auto* afr = uevr_afr_state(session);
    if (!afr) return false;
    std::scoped_lock lock(afr->mutex);
    if (afr->inside) return false;
    const auto rewrite = afr->rewrite_display_time;
    afr->rewrite_display_time.reset();
    afr->eye_releases = 0;
    const auto second_pose = afr->second_pose_valid ? std::optional<std::array<XrPosef, 2>>(afr->second_pose) : std::nullopt;
    const bool pair_reconstructed = std::exchange(afr->pair_reconstructed, false);
    const XrTime second_time = afr->second_pose_valid ? afr->second_time : 0;
    afr->second_pose_valid = false;
    bool layout = false;
    std::array<XrSwapchain, 2> eyes{};
    std::vector<UevrCachedLayer> layers;
    std::size_t eye_layer{};
    XrSpace space{XR_NULL_HANDLE};
    std::array<XrFovf, 2> fov{};
    std::array<XrPosef, 2> poses{};
    std::array<XrRect2Di, 2> rects{};
    std::array<std::uint32_t, 2> widths{}, heights{};
    if (info && info->type == XR_TYPE_FRAME_END_INFO && info->layers) {
        try {
            for (std::uint32_t i = 0; i < info->layerCount; ++i) {
                const auto* base = info->layers[i];
                if (!base) continue;
                UevrCachedLayer cached{};
                cached.type = base->type;
                if (base->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                    const auto& p = *reinterpret_cast<const XrCompositionLayerProjection*>(base);
                    if (!p.views || !p.viewCount) continue;
                    cached.projection = p;
                    cached.projection.next = nullptr;
                    cached.views.assign(p.views, p.views + p.viewCount);
                    for (auto& view : cached.views) view.next = nullptr; // depth belongs to UEVR's frame only
                    // UEVR's AFR projection: two eye swapchains. Each eye is a
                    // rectangle of its image (UEVR crops the asymmetric field).
                    if (p.viewCount == 2 && p.views[0].subImage.swapchain != p.views[1].subImage.swapchain) {
                        bool inside_images = true;
                        for (unsigned eye = 0; eye < 2; ++eye) {
                            const auto& sub = p.views[eye].subImage;
                            const auto chain = find_swapchain(sub.swapchain);
                            inside_images &= chain && sub.imageArrayIndex == 0 && sub.imageRect.offset.x >= 0 &&
                                sub.imageRect.offset.y >= 0 && sub.imageRect.extent.width > 0 && sub.imageRect.extent.height > 0 &&
                                std::uint32_t(sub.imageRect.offset.x + sub.imageRect.extent.width) <= chain->create_info.width &&
                                std::uint32_t(sub.imageRect.offset.y + sub.imageRect.extent.height) <= chain->create_info.height &&
                                chain->create_info.arraySize == 1 && chain->create_info.mipCount == 1;
                            if (chain) { rects[eye] = sub.imageRect; widths[eye] = chain->create_info.width; heights[eye] = chain->create_info.height; }
                        }
                        if (inside_images) {
                            layout = true;
                            eyes = {p.views[0].subImage.swapchain, p.views[1].subImage.swapchain};
                            eye_layer = layers.size();
                            space = p.space;
                            fov = {p.views[0].fov, p.views[1].fov};
                            poses = {p.views[0].pose, p.views[1].pose};
                        }
                    }
                } else if (base->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
                    cached.quad = *reinterpret_cast<const XrCompositionLayerQuad*>(base);
                    cached.quad.next = nullptr;
                } else if (base->type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR) {
                    cached.cylinder = *reinterpret_cast<const XrCompositionLayerCylinderKHR*>(base);
                    cached.cylinder.next = nullptr;
                } else {
                    continue; // an inserted frame leaves out what it cannot copy
                }
                layers.push_back(std::move(cached));
            }
        } catch (...) {
            layout = false;
        }
    }
    const auto settings = uevr_mod_settings();
    // Very Late synchronisation (UEVR's default) waits and begins the frame
    // before the first eye is rendered; with Late the first eye is released
    // before the frame is begun, so no frame can be ended there.
    const std::uint32_t off_reasons = (uevr_afr_osr_wanted(session) ? 0u : 1u) | (settings.valid ? 0u : 2u) |
        (settings.rendering_method == xrfg::kUevrRenderingMethodAlternating ? 0u : 4u) |
        (settings.synchronization == xrfg::kUevrSynchronizationVeryLate ? 0u : 8u) | (layout ? 0u : 16u);
    const bool wanted = off_reasons == 0;
    auto& stock=uevr_stock_bootstrap::state();
    const bool native=session.graphics_binding==SessionGraphicsBinding::d3d12 && !session.d3d11_bridge && !session.vulkan_bridge;
    const bool uevr_alt=settings.valid && settings.rendering_method==xrfg::kUevrRenderingMethodAlternating;
    const bool osr_requested=uevr_afr_osr_wanted(session) && layout && uevr_alt;
    const bool guided_aer_requested=!osr_requested && layout && native && uevr_alt &&
        session.menu_enabled && session.nvidia_options.ofr &&
        ((session.nvidia_options.rife_model<0 &&
          (session.hybrid_requested || session.frame_generation_mode!=xrfg::D3D12FrameGenerationMode::ofxr)) ||
         session.rife_guided_mv);
    const bool stock_installed=stock.installed.load(std::memory_order_acquire);
    if(stock_installed) {
        const bool requested=wanted || guided_aer_requested;
        stock.requested.store(requested,std::memory_order_release);
        if(!requested){std::scoped_lock stock_lock(stock.mutex);stock.policy.begin({},false);}
        if(requested)uevr_register_camera_feed();
    }
    const bool any_aer_requested = !osr_requested && layout && uevr_alt &&
        session.menu_enabled && session.nvidia_options.ofr;
    const bool stock_ready = stock_installed && uevr_stock_bootstrap::ready();
    session.uevr_blocker_mask.store(
        xrfg::uevr_setup_blocker_mask(settings.bootstrap_reasons, stock_ready,
            osr_requested, guided_aer_requested, uevr_alt,
            settings.ghosting_fix, settings.synchronization, stock_installed, any_aer_requested),
        std::memory_order_release);
    // Changed pixels require a completed second-frame receipt. Untouched raw
    // pairs can pass through when no reconstruction source was available.
    out.discard = wanted && session.independent_pacing && session.private_runtime &&
        !session.menu_enabled && pair_reconstructed && (!second_pose || second_time <= 0);
    if (off_reasons != afr->off_reasons) {
        // 1407: why OSR is off (0 = on): 1 session (binding, Luke, Reconstruction
        // setting, ini), 2 UEVR settings unreadable, 4 not Alternating/AFR,
        // 8 not Very Late, 16 no two-eye projection; b = rendering method,
        // c = synchronisation mode.
        xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage, off_reasons, 1407,
            static_cast<std::uint64_t>(static_cast<std::int64_t>(settings.rendering_method)),
            static_cast<std::uint64_t>(static_cast<std::int64_t>(settings.synchronization)));
        afr->off_reasons = off_reasons;
    }
    const bool aer_sync_supported = settings.synchronization == xrfg::kUevrSynchronizationVeryLate ||
        settings.synchronization == xrfg::kUevrSynchronizationLate;
    const bool aer_yaw_wanted = !wanted && layout && session.menu_enabled && session.nvidia_options.ofr &&
        settings.valid && settings.rendering_method == xrfg::kUevrRenderingMethodAlternating &&
        aer_sync_supported;
    const std::int64_t half_pair_ns = aer_yaw_wanted
        ? xrfg::uevr_aer_half_pair_ns(afr->display_period, session.independent_pacing, session.independent_aer_double_requested)
        : 0;
    auto& aer_feed = uevr_camera_feed();
    aer_feed.aer_half_pair_ns.store(half_pair_ns, std::memory_order_release);
    aer_feed.aer_decoupled_pitch.store(settings.decoupled_pitch, std::memory_order_release);
    const int sync_value = aer_yaw_wanted ? settings.synchronization : -1;
    const int prev_sync = aer_feed.aer_sync_mode.exchange(sync_value, std::memory_order_acq_rel);
    if (aer_yaw_wanted != afr->aer_yaw_active || prev_sync != sync_value) {
        afr->aer_yaw_active = aer_yaw_wanted;
        aer_feed.aer_yaw_active.store(aer_yaw_wanted, std::memory_order_release);
        std::scoped_lock feed_lock(aer_feed.mutex);
        aer_feed.last_post_eye = 2;
        aer_feed.last_post_eye_frame = 0;
        aer_feed.aer_yaw.reset();
    }
    if (wanted || aer_yaw_wanted) uevr_register_camera_feed();
    if (wanted != afr->active) {
        xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage,
            wanted ? 1 : 0, 1400, static_cast<std::uint64_t>(settings.rendering_method),
            (layout ? 1u : 0u) | (settings.valid ? 2u : 0u) | (settings.ghosting_fix ? 4u : 0u) |
            (static_cast<std::uint64_t>(settings.synchronization & 0xff) << 8));
        afr->active = wanted;
        uevr_afr_reset_sources(*afr);
        afr->captured_eye.reset();
        {std::scoped_lock pose_lock(afr->pose_mutex); afr->located = false;}
        if (!wanted) {
            afr->source_guide.reset();
            {
                std::scoped_lock nr_lock(afr->nr_guide_mutex);
                afr->nr_guide_swapchain = XR_NULL_HANDLE;
                afr->nr_guide_forbid_raw_fallback = false;
                afr->nr_guide.reset();
            }
            for (const auto sc : afr->eye_swapchain) {
                if (const auto chain = find_swapchain(sc)) {
                    std::scoped_lock chain_lock(chain->mutex);
                    if (chain->last_released_motion_vectors &&
                        chain->last_released_motion_vectors->eye_count >= 1 &&
                        chain->last_released_motion_vectors->eyes[0] &&
                        (chain->last_released_motion_vectors->eyes[0]->stream >> 32) == 0x55455652ULL) {
                        chain->last_released_motion_vectors.reset();
                    }
                }
            }
            afr->used_source_serial = {};
            std::scoped_lock gpu_lock(session.gpu_mutex);
            afr->renderer.release_resources();
        }
        session.uevr_osr_active.store(wanted, std::memory_order_release);
        xrfg::autonomous::uevr_osr_attached.store(wanted, std::memory_order_release);
    }
    if (layout) {
        if (afr->eye_swapchain != eyes) uevr_afr_reset_sources(*afr);
        afr->layout = true;
        afr->eye_swapchain = eyes;
        afr->eye_layer = eye_layer;
        afr->space = space;
        afr->located_space.store((wanted || aer_yaw_wanted) ? space : XR_NULL_HANDLE, std::memory_order_release);
        afr->fov = fov;
        afr->submitted_pose = poses;
        afr->rect = rects;
        afr->image_width = widths;
        afr->image_height = heights;
        afr->blend = info->environmentBlendMode;
        afr->layers = std::move(layers);
    } else {
        afr->layout = false;
        afr->located_space.store(XR_NULL_HANDLE, std::memory_order_release);
    }
    // UEVR's frame: in OSR-only direct submission the runtime reprojects from
    // the pose its second eye was relocated for. When frame generation's
    // presenter is active, xrEndFrame queues a synthesis job instead of calling
    // private_runtime->end_frame() directly; setting next_content_time here
    // would be stolen by an unrelated worker packet and trigger stale_pose drops.
    if (wanted && second_pose && second_time && uevr_afr_uses_direct_content_time(session))
        session.private_runtime->set_next_end_content_time(second_time);
    // 1416: a frame without the two-eye AFR layout while OSR ran: result =
    // layer count; b = type of each of the first four layers (16 bits each);
    // c = views of the first projection << 32 | 1 if its two swapchains differ.
    if (!layout && afr->active && info && info->layers) {
        std::uint64_t types = 0, views = 0;
        for (std::uint32_t l = 0; l < info->layerCount && l < 4; ++l)
            if (info->layers[l]) types |= (static_cast<std::uint64_t>(info->layers[l]->type) & 0xffff) << (16 * l);
        for (std::uint32_t l = 0; l < info->layerCount; ++l) {
            const auto* base = info->layers[l];
            if (!base || base->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
            const auto& p = *reinterpret_cast<const XrCompositionLayerProjection*>(base);
            views = (static_cast<std::uint64_t>(p.viewCount) << 32) |
                (p.viewCount == 2 && p.views && p.views[0].subImage.swapchain != p.views[1].subImage.swapchain ? 1u : 0u);
            break;
        }
        xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage, info->layerCount, 1416, types, views);
    }
    if (!info || info->type != XR_TYPE_FRAME_END_INFO || (!rewrite && !(wanted && second_pose))) return false;
    out.info = *info;
    if (rewrite) out.info.displayTime = *rewrite;
    if (wanted && second_pose && info->layers) {
        try {
            out.layers.assign(info->layers, info->layers + info->layerCount);
            for (auto& header : out.layers) {
                if (!header || header->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
                const auto& p = *reinterpret_cast<const XrCompositionLayerProjection*>(header);
                if (p.viewCount != 2 || !p.views) continue;
                const bool eyes = p.views[0].subImage.swapchain == afr->eye_swapchain[0] &&
                    p.views[1].subImage.swapchain == afr->eye_swapchain[1];
                if (eyes) {
                    // 1410: what UEVR submitted, before it is replaced. result =
                    // millidegrees between UEVR's right view and the right eye's
                    // render pose; b = display time of the pose query UEVR's
                    // right view equals, minus this frame's display time, in
                    // microseconds (INT32_MIN: none of the last eight);
                    // c = this frame's display time.
                    std::int64_t offset = INT32_MIN;
                    {
                        auto& feed = uevr_camera_feed();
                        std::scoped_lock feed_lock(feed.mutex);
                        for (const auto& located : feed.located) {
                            const auto& v = located.poses[1];
                            const auto& s = p.views[1].pose;
                            if (located.time && v.orientation.x == s.orientation.x && v.orientation.y == s.orientation.y &&
                                v.orientation.z == s.orientation.z && v.orientation.w == s.orientation.w &&
                                v.position.x == s.position.x && v.position.y == s.position.y && v.position.z == s.position.z)
                                offset = (located.time - out.info.displayTime) / 1000;
                        }
                    }
                    xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage,
                        static_cast<std::int64_t>(uevr_angle_degrees(p.views[1].pose.orientation, (*second_pose)[1].orientation) * 1000.0F),
                        1410, static_cast<std::uint64_t>(offset), static_cast<std::uint64_t>(out.info.displayTime));
                }
                auto& projection = out.projections.emplace_back(p);
                auto& views = out.views.emplace_back(p.views, p.views + p.viewCount);
                for (unsigned eye = 0; eye < 2; ++eye) views[eye].pose = (*second_pose)[eye];
                projection.views = views.data();
                header = reinterpret_cast<const XrCompositionLayerBaseHeader*>(&projection);
            }
            out.info.layers = out.layers.data();
        } catch (...) {
            out.info = *info;
            if (rewrite) out.info.displayTime = *rewrite;
        }
    }
    return true;
}

void uevr_afr_observe_wait(SessionState& session, const XrFrameState* frame_state) {
    auto* afr = session.uevr_afr.get();
    if (!afr || !frame_state) return;
    std::scoped_lock lock(afr->mutex);
    if (afr->inside) return;
    afr->application_display_time = frame_state->predictedDisplayTime;
    if (frame_state->predictedDisplayPeriod > 0) afr->display_period = frame_state->predictedDisplayPeriod;
}

xrfg::UevrXrPose uevr_xr_pose(const XrPosef& pose) noexcept;

void uevr_afr_observe_locate(SessionState& session, const XrViewLocateInfo& info,
    const XrViewState& view_state, std::uint32_t count, const XrView* views) {
    auto* afr = session.uevr_afr.get();
    if (!afr || !views || count != 2) return;
    constexpr XrViewStateFlags kValid = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
    if ((view_state.viewStateFlags & kValid) != kValid) return;
    if (info.space == XR_NULL_HANDLE || info.space != afr->located_space.load(std::memory_order_acquire)) return;
    {
        std::scoped_lock lock(afr->pose_mutex);
        afr->located_pose = {views[0].pose, views[1].pose};
        afr->located = true;
    }
    auto& feed = uevr_camera_feed();
    std::scoped_lock feed_lock(feed.mutex);
    feed.last_xr = {uevr_xr_pose(views[0].pose), uevr_xr_pose(views[1].pose)};
    feed.last_xr_time = info.displayTime;
    feed.last_xr_valid = true;
    feed.located[feed.located_next++ % feed.located.size()] = {info.displayTime, {views[0].pose, views[1].pose}};
}

xrfg::UevrXrPose uevr_xr_pose(const XrPosef& pose) noexcept {
    return {{pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w},
        {pose.position.x, pose.position.y, pose.position.z}};
}

bool uevr_afr_reconstruct(SessionState& session, UevrAfrOsrState& afr, const UevrAfrSource& captured);

// Consume observations for EVERY actual source capture, including a source
// that reconstruction will refuse. Otherwise its camera survives to warp the
// next image. Observation advances independently of generation, as in AER.
UevrAfrSource uevr_afr_capture_source(SessionState& session, UevrAfrOsrState& afr,
    XrSwapchain swapchain, unsigned eye, unsigned index, ID3D12Resource* image) {
    UevrAfrSource captured{};
    captured.swapchain = swapchain; captured.eye = eye; captured.image_index = index;
    captured.application_image = image; captured.generation = afr.source_generation;
    captured.physical_eye = afr.last_physical < 2 ? 1 - afr.last_physical : eye;
    const auto now = GetTickCount64();
    {
        auto& feed = uevr_camera_feed();
        std::scoped_lock lock(feed.mutex);
        captured.newest_xr = feed.last_xr[0]; captured.newest_xr_time = feed.last_xr_time;
        captured.queued_before = feed.queue.size();
        if (const auto* front = feed.queue.front()) captured.front_offset_us = front->xr_valid
            ? (front->xr_time - afr.application_display_time) / 1000 : INT32_MIN;
        const auto latest_pose = afr.application_display_time > 0 && afr.display_period > 0
            ? afr.application_display_time + afr.display_period / 2 : 0;
        if (const auto taken = feed.queue.take_eye(eye, now, 200, latest_pose)) {
            captured.camera = taken->camera;
            captured.physical_eye = taken->eye;
        }
        for (const auto& located : feed.located) {
            if (!located.time) continue;
            if (!captured.pair_pose || std::llabs(located.time - afr.application_display_time) <
                std::llabs(captured.pair_pose->first - afr.application_display_time))
                captured.pair_pose = std::make_pair(located.time, located.poses);
        }
    }
    afr.last_physical = captured.physical_eye;
    if (captured.camera) {
        if (afr.last_camera_sequence && captured.camera->sequence != afr.last_camera_sequence + 1)
            uevr_afr_source_gap(afr);
        afr.last_camera_sequence = captured.camera->sequence;
    } else uevr_afr_source_gap(afr);
    const auto guides = xrfg::resolve_dlss_motion_vectors(1, session.d3d12_queue.Get());
    captured.guide = guides && guides->eye_count ? guides->eyes[0] : nullptr;
    if (captured.guide && captured.guide->publication > afr.last_publication) {
        const auto& guide = *captured.guide;
        captured.fresh_guide = true;
        if (afr.last_publication && guide.publication != afr.last_publication + 1)
            uevr_afr_source_gap(afr);
        auto& prior = afr.source_identity[eye];
        if (prior.swapchain && (prior.swapchain != swapchain || prior.stream != guide.stream || prior.epoch != guide.epoch))
            uevr_afr_source_gap(afr);
        prior = {swapchain, guide.stream, guide.epoch};
        afr.last_publication = guide.publication;
        xrfg::foveated::report_stream_eye_exact(guide.stream, static_cast<int>(eye));
        uevr_stock_bootstrap::observe(eye,{guide.stream,guide.epoch,guide.serial,guide.previous_serial,guide.publication,guide.reset});
    } else uevr_afr_source_gap(afr);
    {
        std::scoped_lock gpu_lock(session.gpu_mutex);
        captured.result = afr.renderer.capture_source(session.d3d12_device.Get(), session.d3d12_queue.Get(),
            image, D3D12_RESOURCE_STATE_RENDER_TARGET, eye, &captured.pixels);
    }
    if (FAILED(captured.result)) uevr_afr_source_gap(afr);
    // 1420/1421 join the exact colour-capture serial to its guide and camera.
    auto& logger = xrfg::bridge_flight_logger();
    logger.event(xrfg::BridgeFlightOperation::luke_afw_stage, eye, 1420,
        captured.pixels.serial, captured.guide ? captured.guide->publication : 0);
    logger.event(xrfg::BridgeFlightOperation::luke_afw_stage, eye, 1421,
        captured.pixels.serial, captured.camera ? captured.camera->sequence : 0);
    logger.event(xrfg::BridgeFlightOperation::luke_afw_stage, eye | (captured.physical_eye << 8), 1409,
        captured.camera ? captured.camera->sequence : 0,
        (static_cast<std::uint64_t>(captured.queued_before) << 32) |
            static_cast<std::uint32_t>(static_cast<std::int32_t>(captured.front_offset_us)));
    return captured;
}

// Before the application's release: own the pixels, guide and pose together.
void uevr_afr_before_release(const std::shared_ptr<SwapchainState>& chain) {
    if (!chain || !chain->session) return;
    auto* afr = chain->session->uevr_afr.get();
    if (!afr) return;
    std::scoped_lock lock(afr->mutex);
    if(!afr->inside && afr->layout && !afr->active && uevr_stock_bootstrap::active()) {
        unsigned native_eye=2;
        for(unsigned e=0;e<2;++e)if(afr->eye_swapchain[e]==chain->handle)native_eye=e;
        if(native_eye<2) {
            const bool was_ready=uevr_stock_bootstrap::ready();
            const auto [preferred_stream,min_publication]=uevr_stock_bootstrap::expected_eye(native_eye);
            const auto id=xrfg::peek_dlss_motion_vector_identity(chain->session->d3d12_queue.Get(),
                chain->create_info.width,chain->create_info.height,preferred_stream,min_publication);
            if (id.stream) xrfg::foveated::report_stream_eye_exact(id.stream, static_cast<int>(native_eye));
            uevr_stock_bootstrap::observe(native_eye,id);
            if(!was_ready)for(auto handle:afr->eye_swapchain)if(auto eye_chain=find_swapchain(handle)) {
                std::scoped_lock eye_lock(eye_chain->mutex);eye_chain->fsr_eye_identity={};
            }
        }
    }
    if (!afr->active || afr->inside || !afr->layout) return;
    unsigned eye = 2;
    for (unsigned i = 0; i < 2; ++i) if (afr->eye_swapchain[i] == chain->handle) eye = i;
    if (eye > 1) return;
    afr->captured_eye.reset(); afr->reconstructed_eye = 2;
    afr->frame_pose_valid = false; afr->source_guide.reset();
    Microsoft::WRL::ComPtr<ID3D12Resource> image;
    unsigned index{};
    {
        std::scoped_lock chain_lock(chain->mutex);
        if (chain->acquired_indices.empty()) return;
        index = chain->acquired_indices.front();
        if (index < chain->enumerated_d3d12_images.size()) image = chain->enumerated_d3d12_images[index];
    }
    auto& session = *chain->session;
    const auto captured = uevr_afr_capture_source(session, *afr, chain->handle, eye, index, image.Get());
    if (FAILED(captured.result)) {
        xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage, captured.result, 1406, eye, 0);
        return;
    }
    afr->captured_eye = eye;
    afr->reconstructed_eye = uevr_afr_reconstruct(session, *afr, captured) ? eye : 2;
}

// Use verified game-camera movement for the held eye, otherwise retain the
// half-step that smooths stick turns. HMD motion is relocated separately.
// Keep this policy separate from GPU reconstruction for regression coverage.
double uevr_afr_stick_yaw(const SessionState& session, UevrAfrOsrState& afr,
    const xrfg::UevrEyeCamera& camera, bool relocated, double& carried, double slot_yaw = 0,
    double pair_turn = 0) noexcept {
    const double base_yaw = camera.base_rotation[1];
    const bool hybrid = session.menu_enabled && session.hybrid_requested &&
        session.frame_generation_mode == xrfg::D3D12FrameGenerationMode::ofxr && session.nvidia_options.rife_model < 0;
    afr.game_yaw_status = camera.game_yaw_valid ? 1 : 0;
    afr.game_yaw_delta = 0;
    if (afr.eye_releases == 0) {
        const double step = afr.pair_yaw_valid ? xrfg::uevr_wrap_degrees(base_yaw - afr.pair_yaw) : 0;
        // UE yaw turns right; the OpenXR yaw turns left.
        const double head_yaw = camera.xr_valid ? -xrfg::uevr_xr_yaw_degrees(camera.xr_eyes[0].orientation) : 0;
        const double added_yaw = xrfg::uevr_wrap_degrees(camera.rotation[1] - base_yaw);
        double stick = step;
        if (camera.xr_valid && afr.pair_head_valid) {
            const double head_step = xrfg::uevr_wrap_degrees(head_yaw - afr.pair_head_yaw);
            const double added_step = xrfg::uevr_wrap_degrees(added_yaw - afr.pair_added_yaw);
            stick = xrfg::uevr_stick_yaw_step(step, head_step, added_step);
            carried = step - stick;
            // Distinguish games where UEVR adds HMD yaw on top of base_yaw
            // (so PlayerCameraManager yaw is head-independent) from HMD-aiming
            // profiles where the engine camera carries HMD rotation itself.
            if (std::abs(head_step) >= 0.05) {
                if (std::abs(carried) < 0.05 && head_step * added_step > 0 &&
                    std::abs(added_step) >= 0.5 * std::abs(head_step)) {
                    afr.game_yaw_head_independent_checks =
                        std::min(3U, afr.game_yaw_head_independent_checks + 1);
                } else if (std::abs(carried) >= 0.15 ||
                    (std::abs(head_step) >= 0.15 &&
                     (head_step * added_step <= 0 || std::abs(added_step) < 0.35 * std::abs(head_step)))) {
                    afr.game_yaw_head_independent_checks = 0;
                }
            }
        } else if (!camera.xr_valid) {
            afr.game_yaw_head_independent_checks = 0;
        }
        afr.pair_yaw_step = std::abs(stick) < 30 ? stick : 0;
        afr.pair_yaw = base_yaw;
        afr.pair_yaw_valid = true;
        afr.pair_head_yaw = head_yaw;
        afr.pair_added_yaw = added_yaw;
        afr.pair_head_valid = camera.xr_valid;
        afr.pair_game_valid = hybrid && camera.game_yaw_valid && camera.game_camera && camera.game_frame;
        if (afr.pair_game_valid) {
            const double offset = xrfg::uevr_wrap_degrees(base_yaw - camera.game_yaw);
            if (afr.game_camera != camera.game_camera) afr.game_yaw_head_independent_checks = 0;
            if (afr.game_camera == camera.game_camera && afr.game_yaw_matches &&
                std::abs(xrfg::uevr_wrap_degrees(offset - afr.game_yaw_offset)) < .25)
                afr.game_yaw_matches = std::min(3U, afr.game_yaw_matches + 1);
            else { afr.game_yaw_matches = 1; afr.game_yaw_motion_checks = 0; }
            afr.game_yaw_offset = offset; afr.game_camera = camera.game_camera;
            afr.pair_game_yaw = camera.game_yaw; afr.pair_game_frame = camera.game_frame;
            afr.pair_slot_yaw = slot_yaw;
        } else { afr.game_yaw_matches = afr.game_yaw_motion_checks = afr.game_yaw_head_independent_checks = 0; }
    } else if (afr.pair_yaw_valid && std::abs(xrfg::uevr_wrap_degrees(base_yaw - afr.pair_yaw)) < 1e-3 && relocated) {
        const double predicted = afr.pair_yaw_step * .5;
        const double slot_delta = std::abs(xrfg::uevr_wrap_degrees(slot_yaw - afr.pair_slot_yaw));
        const bool head_quiet = slot_delta < .05;
        const bool head_independent = camera.xr_valid &&
            afr.game_yaw_head_independent_checks >= 2 && pair_turn <= .08 && slot_delta < 15.0;
        if (head_independent) afr.game_yaw_status |= 8;
        if (hybrid && afr.pair_game_valid && camera.game_yaw_valid && afr.game_yaw_matches >= 2 &&
            camera.game_camera == afr.game_camera && camera.game_frame > afr.pair_game_frame &&
            (head_quiet || head_independent)) {
            const double observed = xrfg::uevr_wrap_degrees(camera.game_yaw - afr.pair_game_yaw);
            afr.game_yaw_delta = observed; afr.game_yaw_status |= 2;
            // A stale pair-held cache must never disable smooth turning.
            // First prove that this source advances on moving second frames.
            if (std::abs(predicted) > .1 && observed * predicted > 0 &&
                std::abs(observed - predicted) < .25 + .25 * std::abs(predicted))
                afr.game_yaw_motion_checks = std::min(2U, afr.game_yaw_motion_checks + 1);
            if (std::abs(observed) >= 30) afr.game_yaw_motion_checks = 0;
            if (afr.game_yaw_motion_checks >= 2) {
                afr.game_yaw_status |= 4;
                return observed;
            }
        }
        return afr.pair_yaw_step * 0.5;
    }
    return 0;
}

// Reconstructs the other eye from the eye just released and writes it into
// the other eye's swapchain. Locked by the caller.
bool uevr_afr_reconstruct(SessionState& session, UevrAfrOsrState& afr, const UevrAfrSource& captured) {
    const unsigned source_eye = captured.eye;
    const auto same_image = captured.application_image.Get();
    const unsigned destination_eye = 1 - source_eye;
    const auto refuse = [&](std::uint32_t reason, std::uint64_t detail = 0) {
        ++afr.refusals;
        uevr_afr_source_gap(afr);
        afr.frame_pose_valid = false;
        xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage,
            static_cast<std::int64_t>(reason), 1404, source_eye, detail);
        return false;
    };
    if (source_eye > 1 || captured.swapchain != afr.eye_swapchain[source_eye] ||
        captured.generation != afr.source_generation || !afr.renderer.source_matches(captured.pixels) ||
        captured.pixels.serial <= afr.used_source_serial[source_eye]) return refuse(11, captured.pixels.serial);
    afr.used_source_serial[source_eye] = captured.pixels.serial;
    const auto destination = find_swapchain(afr.eye_swapchain[destination_eye]);
    const auto source = find_swapchain(afr.eye_swapchain[source_eye]);
    if (!destination || !source) return refuse(1);
    if (destination->create_info.width != source->create_info.width ||
        destination->create_info.height != source->create_info.height) return refuse(2);

    if(!uevr_stock_bootstrap_ready())return refuse(12);
    const auto& guide = captured.guide;
    if (!guide) return refuse(3);
    if (!captured.fresh_guide) return refuse(4, guide->publication);
    const auto now = GetTickCount64();
    const auto& camera = captured.camera;
    const unsigned physical_source = captured.physical_eye;
    const auto& pair_pose = captured.pair_pose;
    const auto& newest_xr = captured.newest_xr;
    const auto newest_xr_time = captured.newest_xr_time;
    if (session.independent_pacing && session.private_runtime && (!camera || !camera->xr_valid)) {
        afr.reset_pending = true;
        return refuse(9, camera ? camera->sequence : 0);
    }
    const auto settings = uevr_mod_settings();
    const float world_to_meters = camera && camera->world_to_meters > 0 ? camera->world_to_meters : 100.0F;
    const float units = world_to_meters * settings.world_scale;
    const float near_plane = guide->camera_near > 0 ? guide->camera_near : 10.0F;

    // The two eyes of the instant this eye was rendered for: the pose query
    // UEVR made for its view. Its newest query can already belong to the
    // next frame, a display period further on (UE's game thread runs ahead).
    std::array<XrPosef, 2> poses = afr.submitted_pose;
    unsigned pose_source = 0; // 0 last submitted, 1 this pair's display time, 2 the camera's own query
    std::int64_t pose_time = 0;
    if (camera && camera->xr_valid) {
        for (unsigned eye = 0; eye < 2; ++eye) {
            const auto& p = camera->xr_eyes[eye];
            poses[eye].orientation = {p.orientation[0], p.orientation[1], p.orientation[2], p.orientation[3]};
            poses[eye].position = {p.position[0], p.position[1], p.position[2]};
        }
        pose_source = 2;
        pose_time = camera->xr_time;
    } else if (pair_pose) {
        poses = pair_pose->second;
        pose_source = 1;
        pose_time = pair_pose->first;
    }
    // The pose of this frame's display slot. UEVR samples the head once per
    // pair and renders both frames with it; here both eyes of the frame are
    // relocated to the slot pose, so content, submitted pose and slot agree
    // whatever the runtime keys its reprojection on, and head tracking runs
    // at the frame rate again. Without a slot pose the frame keeps UEVR's.
    std::array<XrPosef, 2> slot = poses;
    bool relocated = false;
    // The slot this frame is shown in. The display time UEVR's frame (or the
    // inserted one) was waited for is the private runtime's continuous
    // prediction: 2.6 ms ahead of the frame's real native slot on average,
    // 1.9 ms sd, with 5-9 ms drift episodes (r20 log matched by packet
    // sequence). Relocated there, the head pose wandered against the display
    // grid: a jitter a couple of times a second while turning. Snapped to the
    // grid of native slots it is the frame's real slot for 98.6% of frames:
    // the last native slot plus whole periods, rounded with a 0.4-period
    // bias. Not one period after that last slot (r15-r18): the queue is two
    // frames deep, so that slot belongs to an earlier frame.
    XrTime slot_time = afr.application_display_time;
    bool snapped = false;
    if (session.private_runtime && afr.display_period > 0 && slot_time) {
        const auto anchor = session.private_runtime->native_slot_anchor();
        const auto [snapped_time, did_snap] = xrfg::uevr_snap_osr_slot_time(
            slot_time, anchor.last_display_time, afr.display_period,
            anchor.pending, anchor.last_delivered_time, session.independent_pacing, kUevrSlotSnapBias);
        slot_time = snapped_time;
        snapped = did_snap;
    }
    if (camera && camera->xr_valid && afr.space != XR_NULL_HANDLE && slot_time &&
        session.dispatch && session.dispatch->locate_views) {
        XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
        locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        locate.displayTime = slot_time;
        locate.space = afr.space;
        XrViewState view_state{XR_TYPE_VIEW_STATE};
        XrView views[2]{{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
        std::uint32_t count{};
        constexpr XrViewStateFlags kValid = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
        if (XR_SUCCEEDED(session.dispatch->locate_views(session.handle, &locate, &view_state, 2, &count, views)) &&
            count == 2 && (view_state.viewStateFlags & kValid) == kValid) {
            slot = {views[0].pose, views[1].pose};
            relocated = true;
            pose_source = snapped ? 4 : 3;
            pose_time = slot_time;
        }
    }
    const auto& submitted = relocated ? slot : poses;
    if (session.independent_pacing && session.private_runtime && !relocated) {
        afr.reset_pending = true;
        return refuse(10, static_cast<std::uint64_t>(pose_time));
    }
    // 1408: result = source eye | pose source << 8 (0 last submitted, 1 the
    // query nearest this pair's display time, 2 the camera's own query, 3 the
    // slot pose both eyes are relocated to, 4 the same snapped to the native
    // slot grid); a = stage; b = display time of the pose used; c = UEVR's
    // display time.
    xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage, source_eye | (pose_source << 8), 1408,
        static_cast<std::uint64_t>(pose_time), static_cast<std::uint64_t>(afr.application_display_time));
    // 1412: yaws, degrees as float bits. result = source eye; b = the HMD yaw
    // UEVR added to this view (its rotation after the callback minus the
    // engine's before it) << 32 | yaw of the locate stamped on the view;
    // c = yaw of the newest locate << 32 | yaw of the pose submitted for this
    // frame (view 0). With a still head all four are constant; turning, the
    // stamped yaw must follow UEVR's and the submitted yaw must equal the stamped.
    if (camera) {
        const auto bits = [](float v) { std::uint32_t b{}; std::memcpy(&b, &v, sizeof(b)); return static_cast<std::uint64_t>(b); };
        const float used = static_cast<float>(xrfg::uevr_wrap_degrees(camera->rotation[1] - camera->base_rotation[1]));
        const float stamped = camera->xr_valid ? xrfg::uevr_xr_yaw_degrees(camera->xr_eyes[0].orientation) : 0.0F;
        const float newest = xrfg::uevr_xr_yaw_degrees(newest_xr.orientation);
        const float submitted_yaw = xrfg::uevr_xr_yaw_degrees(uevr_xr_pose(submitted[0]).orientation);
        xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage, source_eye, 1412,
            (bits(used) << 32) | bits(stamped), (bits(newest) << 32) | bits(submitted_yaw));
    }
    // From the source eye as rendered (its own locate) to each eye at the slot pose.
    const auto eye_to_eye = xrfg::uevr_eye_to_eye(uevr_xr_pose(poses[physical_source]),
        uevr_xr_pose(slot[1 - physical_source]), units);
    const auto eye_to_same = xrfg::uevr_eye_to_eye(uevr_xr_pose(poses[physical_source]),
        uevr_xr_pose(slot[physical_source]), units);

    xrfg::UevrOsrFrame frame{};
    frame.source = captured.pixels;
    frame.guide = guide.get();
    frame.source_eye = source_eye;
    // Whole images: the field of each eye's image, from its submitted field and rectangle.
    const auto image_projection = [&](unsigned eye) {
        const auto& f = afr.fov[eye];
        const auto& r = afr.rect[eye];
        const auto t = xrfg::uevr_image_tangents(f.angleLeft, f.angleRight, f.angleUp, f.angleDown,
            r.offset.x, r.offset.y, r.extent.width, r.extent.height, afr.image_width[eye], afr.image_height[eye]);
        return xrfg::uevr_projection_tangents(t.left, t.right, t.up, t.down, near_plane);
    };
    frame.source_view_to_clip = image_projection(source_eye);
    frame.destination_view_to_clip = image_projection(destination_eye);
    frame.cameras_valid = camera.has_value();
    frame.reset = afr.reset_pending || guide->reset;
    if (camera) {
        // A floating origin keeps world positions within float precision;
        // moving it invalidates the history kept in the old frame.
        double distance = 0;
        for (int i = 0; i < 3; ++i) distance = std::max(distance, std::abs(camera->location[i] - afr.origin[i]));
        if (!afr.origin_valid || distance > 1000.0 * units) {
            afr.origin = camera->location;
            afr.origin_valid = true;
            frame.reset = true;
        }
        frame.source_view_to_world = xrfg::uevr_view_to_world(*camera, afr.origin);
        frame.source_engine_to_world = xrfg::uevr_engine_to_world(*camera, afr.origin);
        frame.destination_engine_to_world = frame.source_engine_to_world;
        frame.engine_valid = true;
    } else {
        frame.source_view_to_world = xrfg::uevr_identity();
    }
    frame.destination_view_to_world = xrfg::uevr_multiply(eye_to_eye, frame.source_view_to_world);
    frame.same_view_to_world = xrfg::uevr_multiply(eye_to_same, frame.source_view_to_world);
    frame.relocate_same = relocated && same_image != nullptr;
    frame.publish_guides = session.menu_enabled && !session.afw_only;
    // Head relocation and pair-world alignment remain independent of stick prediction.
    double extra_yaw = 0;
    double carried = 0;
    if (camera && !session.menu_enabled && !frame.reset && frame.relocate_same) {
        frame.followed_vertical_step = afr.followed_jump.observe(*camera);
    } else {
        afr.followed_jump = {};
    }
    if (frame.reset || !camera || session.menu_enabled) afr.held_camera = {};
    if (camera) {
        // Both frames of a pair are rendered for one head pose and should sit
        // on one world: the second frame's camera where the first frame's
        // would be from its eye. In Atomic Heart (aim from a controller, the
        // pawn's control rotation) UEVR adds the head's turn on the first
        // frame only and the second keeps the engine's, 1-1.3 deg behind
        // while turning (r40 log); every frame of OSR shows both eyes from
        // one source, so the view alternated and doubled sideways (F8: 20-52
        // px back on each second frame). Computed before uevr_afr_stick_yaw so
        // head-independent game_yaw checks see pair_turn, and applied after.
        double pair_turn = 0, pair_turn_yaw = 0;
        xrfg::UevrTurn pair_turn_matrix{};
        bool apply_pair_turn = false;
        if (afr.eye_releases == 0) {
            afr.pair_view = frame.source_view_to_world;
            afr.pair_pose = uevr_xr_pose(poses[physical_source]);
            afr.pair_pose_time = camera->xr_valid ? camera->xr_time : 0;
            afr.pair_view_valid = camera->xr_valid && !frame.reset;
        } else if (afr.pair_view_valid && camera->xr_valid && camera->xr_time == afr.pair_pose_time && !frame.reset) {
            const auto expected = xrfg::uevr_multiply(
                xrfg::uevr_eye_to_eye(uevr_xr_pose(poses[physical_source]), afr.pair_pose, units), frame.source_view_to_world);
            pair_turn_matrix = xrfg::uevr_turn_between(expected, afr.pair_view);
            pair_turn = xrfg::uevr_turn_degrees(pair_turn_matrix);
            pair_turn_yaw = xrfg::uevr_turn_yaw_degrees(pair_turn_matrix);
            apply_pair_turn = pair_turn > 0.01 && pair_turn < kUevrPairTurnLimitDegrees;
        }
        const double base_yaw = camera->base_rotation[1];
        extra_yaw = uevr_afr_stick_yaw(session, afr, *camera, relocated, carried,
            xrfg::uevr_xr_yaw_degrees(uevr_xr_pose(slot[0]).orientation), pair_turn);
        std::optional<xrfg::UevrHeldCamera::Correction> measured;
        if (!session.menu_enabled && !frame.reset)
            measured = afr.held_camera.observe(*camera, afr.eye_releases == 0, frame.relocate_same,
                uevr_xr_pose(slot[0]), settings.decoupled_pitch);
        if (!measured && extra_yaw != 0) {
            frame.destination_view_to_world = xrfg::uevr_yaw_about_up(frame.destination_view_to_world, extra_yaw);
            frame.same_view_to_world = xrfg::uevr_yaw_about_up(frame.same_view_to_world, extra_yaw);
            frame.destination_engine_to_world = xrfg::uevr_yaw_about_up(frame.destination_engine_to_world, extra_yaw);
        }
        if (apply_pair_turn) {
            frame.destination_view_to_world = xrfg::uevr_turn_in_place(frame.destination_view_to_world, pair_turn_matrix);
            frame.same_view_to_world = xrfg::uevr_turn_in_place(frame.same_view_to_world, pair_turn_matrix);
        }
        if (afr.eye_releases != 0) {
            // 1417: the pair's second frame. result = source eye; b = float
            // bits of the turn onto the first frame's world (degrees) << 32 |
            // float bits of its yaw part (UE yaw); c = 1 applied.
            const auto bits = [](float v) { std::uint32_t b{}; std::memcpy(&b, &v, sizeof(b)); return static_cast<std::uint64_t>(b); };
            xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage, source_eye, 1417,
                (bits(static_cast<float>(pair_turn)) << 32) | bits(static_cast<float>(pair_turn_yaw)),
                apply_pair_turn ? 1 : 0);
        }
        // 1413: result = source eye; b = float bits of the last pair's stick
        // yaw step << 32 | float bits of the yaw added to this frame;
        // c = float bits of the share of the engine's step the head carried
        // (pair's first frame, else 0) << 32 | float bits of this view's engine yaw.
        const auto bits = [](float v) { std::uint32_t b{}; std::memcpy(&b, &v, sizeof(b)); return static_cast<std::uint64_t>(b); };
        if (measured) {
            if (measured->axes & 2u) extra_yaw = measured->yaw;
            const auto turn = [&](const xrfg::UevrMatrix& view) {
                return xrfg::uevr_apply_game_turn(view, frame.source_engine_to_world,
                    measured->pitch, extra_yaw, camera->base_rotation);
            };
            // Correct the common display view after pair alignment. The input
            // camera continues to describe exactly what the game rendered.
            frame.destination_view_to_world = turn(frame.destination_view_to_world);
            frame.same_view_to_world = turn(frame.same_view_to_world);
            frame.destination_engine_to_world = turn(frame.destination_engine_to_world);
        }
        // 1426: source mask and axes, applied UE pitch/yaw, viewport frame.
        if (!session.menu_enabled) {
            const auto code = measured ? (measured->source | (measured->axes << 4)) : 0;
            const auto applied = (bits(static_cast<float>(measured ? measured->pitch : 0)) << 32) |
                bits(static_cast<float>(extra_yaw));
            if (afr.eye_releases != 0)
                xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage,
                    code, 1426, applied, camera->game_frame);
            if (xrfg::two_frame_capture_images_active()) {
                const auto time = static_cast<std::uint64_t>(afr.application_display_time);
                xrfg::two_frame_capture_timeline("uevr_held_camera", code | (afr.eye_releases != 0 ? 256u : 0u),
                    guide->publication, time, applied);
                xrfg::two_frame_capture_timeline("uevr_game_rotation", camera->game_rotation_valid,
                    camera->game_frame, time, (bits(static_cast<float>(camera->game_rotation[0])) << 32) |
                    bits(static_cast<float>(camera->game_rotation[1])));
                if (camera->orbit_target_valid) {
                    const auto relative = [&](unsigned i) { return bits(static_cast<float>(
                        camera->orbit_target[i] - camera->base_location[i])); };
                    xrfg::two_frame_capture_timeline("uevr_camera_to_pawn", relative(2), camera->game_frame,
                        time, (relative(0) << 32) | relative(1));
                    const auto position = [&](unsigned i) { return bits(static_cast<float>(
                        camera->base_location[i] - afr.origin[i])); };
                    xrfg::two_frame_capture_timeline("uevr_game_camera_position", position(2), camera->game_frame,
                        time, (position(0) << 32) | position(1));
                    // 0 unavailable, 1 grounded, 2 falling. The position and
                    // camera-to-pawn rows are in the same Unreal world axes.
                    const unsigned mode = camera->pawn_airborne ? (*camera->pawn_airborne ? 2u : 1u) : 0u;
                    xrfg::two_frame_capture_timeline("uevr_pawn_airborne", mode, camera->game_frame,
                        time, bits(camera->world_to_meters));
                }
            }
        }
        xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage, source_eye, 1413,
            (bits(static_cast<float>(afr.pair_yaw_step)) << 32) | bits(static_cast<float>(extra_yaw)),
            (bits(static_cast<float>(carried)) << 32) | bits(static_cast<float>(base_yaw)));
        // 1422: raw game yaw | measured held-frame delta as float bits;
        // c = frame serial << 8 | valid(1), matched(2), measured yaw used(4), head-independent(8).
        xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage, source_eye, 1422,
            (bits(static_cast<float>(camera->game_yaw)) << 32) | bits(static_cast<float>(afr.game_yaw_delta)),
            (camera->game_frame << 8) | afr.game_yaw_status);
    }
    frame.history_motion = settings.ghosting_fix;
    const auto afw = xrfg::embedded::afw_snapshot().desired;
    frame.mode = afw.mode;
    frame.debug = afw.debug;
    frame.lower_quality = afw.osr_lower_quality;
    frame.units_per_metre = units;
    if (afr.display_period > 0) frame.display_period_ms = static_cast<float>(afr.display_period) / 1.0e6F;

    // The destination eye's next image, through this layer's own swapchain
    // calls so its history and bookkeeping see it like any release.
    XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    std::uint32_t index{};
    std::optional<UevrInsideScope> inside(std::in_place, afr.inside, afr.inside_flag);
    XrResult xr = layer_acquire_swapchain_image_impl(destination->handle, &acquire, &index);
    if (XR_FAILED(xr)) return refuse(5, static_cast<std::uint64_t>(xr));
    XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wait.timeout = 100'000'000;
    xr = layer_wait_swapchain_image_impl(destination->handle, &wait);
    Microsoft::WRL::ComPtr<ID3D12Resource> image;
    if (XR_SUCCEEDED(xr)) {
        std::scoped_lock chain_lock(destination->mutex);
        if (index < destination->enumerated_d3d12_images.size()) image = destination->enumerated_d3d12_images[index];
    }
    xrfg::UevrOsrResult result{};
    if (image) {
        std::scoped_lock gpu_lock(session.gpu_mutex);
        result = afr.renderer.render(session.d3d12_device.Get(), session.d3d12_queue.Get(), frame,
            image.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, same_image, D3D12_RESOURCE_STATE_RENDER_TARGET);
        // F8: the same stage names as Luke Ross OSR, so the same tools read them.
        if (SUCCEEDED(result.result) && xrfg::two_frame_capture_images_active()) {
            xrfg::two_frame_capture_timeline("uevr_followed_vertical",
                unsigned(frame.followed_vertical_step) | (unsigned(result.followed_motion_bound) << 1),
                guide->publication, static_cast<std::uint64_t>(afr.application_display_time), guide->previous_serial);
            xrfg::TwoFrameImageInfo publication{};
            publication.stream = guide->stream;
            publication.capture_serial = guide->publication;
            publication.display_time = static_cast<std::uint64_t>(afr.application_display_time);
            const auto capture = [&](const char* stage, ID3D12Resource* resource, unsigned eye,
                xrfg::TwoFrameImageInfo info) {
                if (!resource) return;
                info.stage = stage;
                info.eye = static_cast<std::int32_t>(eye);
                const auto desc = resource->GetDesc();
                info.width = static_cast<std::uint32_t>(desc.Width);
                info.height = desc.Height;
                static_cast<void>(xrfg::two_frame_capture_record_queue(info, session.d3d12_device.Get(),
                    session.d3d12_queue.Get(), resource, D3D12_RESOURCE_STATE_COMMON));
            };
            capture("afw_source_color", afr.renderer.source_image(source_eye), source_eye, publication);
            capture("afw_generated_eye", afr.renderer.output(), destination_eye, publication);
            if (result.same_rendered) capture("osr_relocated_eye", afr.renderer.same_output(), source_eye, publication);
            const auto prior = afr.renderer.previous_native_peer(source_eye, guide->publication);
            if (prior.image && xrfg::two_frame_capture_claim_uevr_history()) {
                xrfg::TwoFrameImageInfo reference{};
                reference.stream = prior.stream;
                reference.capture_serial = prior.publication;
                capture("osr_previous_native_eye", prior.image, destination_eye, reference);
            }
        }
    }
    {
        std::scoped_lock nr_lock(afr.nr_guide_mutex);
        afr.nr_guide_swapchain = destination->handle;
        afr.nr_guide_forbid_raw_fallback = true;
        afr.nr_guide = (result.guides[destination_eye] && result.guides[destination_eye]->eye_count >= 1)
            ? result.guides[destination_eye]->eyes[0] : nullptr;
    }
    XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    const XrResult released = XR_SUCCEEDED(xr) ? layer_release_swapchain_image_impl(destination->handle, &release) : xr;
    {
        std::scoped_lock nr_lock(afr.nr_guide_mutex);
        if (XR_SUCCEEDED(released) && SUCCEEDED(result.result) &&
            result.guides[source_eye] && result.guides[source_eye]->eye_count >= 1 &&
            result.guides[source_eye]->eyes[0]) {
            afr.nr_guide_swapchain = captured.swapchain;
            afr.nr_guide_forbid_raw_fallback = false;
            afr.nr_guide = result.guides[source_eye]->eyes[0];
        } else {
            afr.nr_guide_swapchain = XR_NULL_HANDLE;
            afr.nr_guide_forbid_raw_fallback = false;
            afr.nr_guide.reset();
        }
    }
    // The release bound the newest DLSS evaluation to the reconstructed eye:
    // this frame's, the real eye's own; frame generation then saw one
    // evaluation for both eyes and DLSS-G refused every frame (generation
    // reason 27). Each eye carries OSR's guide instead: its shown depth and
    // its motion since its previous frame, one unbroken serial chain per eye
    // (DLSS-G refused an eye's guide repeated from the frame before, detail 5).
    // The real eye's is bound after UEVR's release (uevr_afr_after_release).
    if (XR_SUCCEEDED(released) && result.guides[destination_eye]) {
        std::scoped_lock chain_lock(destination->mutex);
        destination->last_released_motion_vectors = result.guides[destination_eye];
    }
    afr.source_guide = result.guides[source_eye];
    inside.reset();
    // 1401: result = HRESULT; a = stage; b = source eye | history used << 8 |
    // vectors used << 9 | camera known << 10 | reset << 11 | refusal << 16;
    // c = DLSS publication.
    xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage, result.result, 1401,
        source_eye | (result.history_used ? 0x100u : 0u) | (result.history_motion_used ? 0x200u : 0u) |
        (frame.cameras_valid ? 0x400u : 0u) | (frame.reset ? 0x800u : 0u) | (result.same_rendered ? 0x1000u : 0u) |
        (static_cast<std::uint64_t>(result.reason) << 16), guide->publication);
    // 1411: geometry receipts. result = source eye; b = float bits of the
    // destination's offset along the source's right axis (world units) << 32
    // | float bits of the destination camera's distance from the history
    // camera (NaN: no history); c = float bits of UEVR's world_to_meters << 32
    // | float bits of the units per metre used.
    {
        const auto bits = [](float v) { std::uint32_t b{}; std::memcpy(&b, &v, sizeof(b)); return static_cast<std::uint64_t>(b); };
        xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage, source_eye, 1411,
            (bits(result.baseline_right) << 32) | bits(result.history_distance),
            (bits(camera ? camera->world_to_meters : 0.0F) << 32) | bits(units));
    }
    // 1415: GPU microseconds of the last completed capture/reconstruction
    // (xrfg/uevr_osr.hpp UevrOsrResult::gpu_us), 16 bits each. result = eye
    // copy out; b = conversion | other-eye OSR << 16 | copy into its swapchain
    // << 32 | relocation << 48; c = history copy.
    if (SUCCEEDED(result.result)) {
        const auto& g = result.gpu_us;
        const auto c16 = [](std::uint32_t v) { return static_cast<std::uint64_t>(std::min<std::uint32_t>(v, 0xffff)); };
        xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage, static_cast<std::int64_t>(g[0]), 1415,
            c16(g[1]) | (c16(g[2]) << 16) | (c16(g[3]) << 32) | (c16(g[4]) << 48), g[5]);
    }
    if (XR_FAILED(xr) || !image) return refuse(6, static_cast<std::uint64_t>(xr));
    if (XR_FAILED(released)) return refuse(7, static_cast<std::uint64_t>(released));
    if (FAILED(result.result)) return refuse(8, result.reason);
    afr.frame_pose = submitted;
    afr.frame_pose_valid = true;
    afr.frame_time = relocated ? slot_time : 0;
    afr.reset_pending = false;
    afr.reconstructed_at = now;
    ++afr.reconstructions;
    if (xrfg::two_frame_capture_images_active())
        xrfg::two_frame_capture_mark_afw_evaluation();
    // The tray and the headset meter show OSR running as for Luke Ross.
    xrfg::embedded::report_osr_configuration(2, result.lower_quality);
    xrfg::embedded::report_afw_evaluation(guide->publication, source_eye, guide->motion_width,
        guide->motion_height, guide->output_width, guide->output_height, guide->scale_x, guide->scale_y, S_OK);
    return true;
}

// The inserted frame: what UEVR's xrEndFrame would carry, frozen at the first
// eye's release, with the pose that eye was rendered for.
struct UevrInsertJob {
    std::vector<UevrCachedLayer> layers;
    std::size_t eye_layer{};
    std::array<XrPosef, 2> pose{};
    bool pose_valid{};
    XrTime display_time{};
    XrEnvironmentBlendMode blend{XR_ENVIRONMENT_BLEND_MODE_OPAQUE};
};

// Ends the frame UEVR began, with both eyes as they now are, and begins the
// one UEVR's coming xrEndFrame will close, on UEVR's render thread. Locked by
// the caller.
//
// The inserted end blocks until the private runtime frees a slot; that block
// is what spaces the pair's two game frames (eye releases 11.2 ms apart on
// average, Dead Island 2 r15 log). Run on another thread (r16), UEVR rendered
// the second frame right after the first and the world moved at 45 Hz. Held
// to one period after UEVR's xrBeginFrame (r17), the releases alternated
// 17/6 ms: that begin comes ~1 ms before the first eye's release, not when
// its rendering starts.
void uevr_afr_insert_frame(SessionState& session, UevrAfrOsrState& afr) {
    std::vector<XrCompositionLayerBaseHeader*> headers;
    std::vector<UevrCachedLayer> layers = afr.layers;
    for (auto& layer : layers) {
        if (layer.type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
            // UEVR's own projection and its Virtual Desktop placeholder both carry the eyes' poses.
            if (afr.frame_pose_valid && layer.views.size() == 2)
                for (unsigned eye = 0; eye < 2; ++eye) layer.views[eye].pose = afr.frame_pose[eye];
            layer.projection.views = layer.views.data();
            layer.projection.viewCount = static_cast<std::uint32_t>(layer.views.size());
            headers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&layer.projection));
        } else if (layer.type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
            headers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&layer.quad));
        } else if (layer.type == XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR) {
            headers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&layer.cylinder));
        }
    }
    XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
    end.displayTime = afr.application_display_time;
    end.environmentBlendMode = afr.blend;
    end.layerCount = static_cast<std::uint32_t>(headers.size());
    end.layers = headers.data();
    bool presenter_was_active{};
    {std::scoped_lock presenter_lock(session.presenter_mutex);
     presenter_was_active = session.presenter_active && !session.presenter_stop_requested;}
    std::optional<UevrInsideScope> inside(std::in_place, afr.inside, afr.inside_flag);
    // In OSR-only direct submission the runtime reprojects from the relocated
    // pose; skip when frame generation's presenter submits asynchronously.
    if (afr.frame_time && uevr_afr_uses_direct_content_time(session))
        session.private_runtime->set_next_end_content_time(afr.frame_time);
    const XrResult ended = layer_end_frame_impl(session.handle, &end);
    XrResult waited = XR_ERROR_CALL_ORDER_INVALID, begun = XR_ERROR_CALL_ORDER_INVALID;
    XrFrameState state{XR_TYPE_FRAME_STATE};
    if (XR_SUCCEEDED(ended)) {
        XrFrameWaitInfo wait{XR_TYPE_FRAME_WAIT_INFO};
        waited = layer_wait_frame_impl(session.handle, &wait, &state);
        if (XR_SUCCEEDED(waited)) {
            XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
            begun = layer_begin_frame_impl(session.handle, &begin);
        }
    }
    inside.reset();
    if (XR_SUCCEEDED(begun)) {
        if (state.predictedDisplayPeriod > 0) afr.display_period = state.predictedDisplayPeriod;
        // With frame generation's presenter the Wait is virtual and returns at
        // once; when the inserted frame was taken at once too, it can hand out
        // the inserted frame's own slot again (+1 ns, Dead Island 2 r45: one
        // in 30 pairs, the one before the freeze). The pair's second frame is
        // a frame of its own: never the same display time.
        XrTime next = state.predictedDisplayTime;
        if (afr.display_period > 0 && next < end.displayTime + afr.display_period / 2)
            next = end.displayTime + afr.display_period;
        afr.rewrite_display_time = next;
        afr.application_display_time = next;
        ++afr.inserted;
    }
    // 1418: who owned the frame loop when the frame was inserted. result =
    // inserted End; b = frame generation's presenter active | pipelined
    // presenter mode << 1 | generation enabled << 2; c = UEVR's display time.
    xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage, ended, 1418,
        (presenter_was_active ? 1u : 0u) | (session.pipelined_presenter_mode ? 2u : 0u) | (session.menu_enabled ? 4u : 0u),
        static_cast<std::uint64_t>(end.displayTime));
    // 1402: result = xrEndFrame of the inserted frame; a = stage; b = wait
    // result << 32 | begin result (low 32 bits each); c = new display time.
    xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage, ended, 1402,
        (static_cast<std::uint64_t>(static_cast<std::uint32_t>(waited)) << 32) | static_cast<std::uint32_t>(begun),
        static_cast<std::uint64_t>(state.predictedDisplayTime));
}

// After the application's release of an eye image.
void uevr_afr_after_release(const std::shared_ptr<SwapchainState>& chain, XrResult release_result) {
    if (!chain || !chain->session) return;
    auto& session = *chain->session;
    auto* afr = session.uevr_afr.get();
    if (!afr) return;
    std::scoped_lock lock(afr->mutex);
    if (!afr->active || afr->inside || !afr->layout) return;
    unsigned eye = 2;
    for (unsigned i = 0; i < 2; ++i) if (afr->eye_swapchain[i] == chain->handle) eye = i;
    if (eye > 1) return;
    const bool reconstructed = afr->reconstructed_eye == eye;
    afr->reconstructed_eye = 2;
    afr->captured_eye.reset();
    {
        std::scoped_lock nr_lock(afr->nr_guide_mutex);
        if (afr->nr_guide_swapchain == chain->handle) {
            afr->nr_guide_swapchain = XR_NULL_HANDLE;
            afr->nr_guide_forbid_raw_fallback = false;
            afr->nr_guide.reset();
        }
    }
    if (reconstructed && afr->source_guide && XR_SUCCEEDED(release_result)) {
        std::scoped_lock chain_lock(chain->mutex);
        chain->last_released_motion_vectors = afr->source_guide;
    }
    afr->source_guide.reset();
    const bool first_eye = afr->eye_releases++ == 0;
    if (reconstructed) afr->pair_reconstructed = true;
    if (XR_FAILED(release_result)) { uevr_afr_source_gap(*afr); return; }
    // Only a pair whose first eye was completed gets a frame of its own;
    // otherwise UEVR's frame goes out as UEVR made it.
    if (reconstructed && first_eye && session.application_frame_in_progress) uevr_afr_insert_frame(session, *afr);
    if (reconstructed && !first_eye) {
        afr->second_pose = afr->frame_pose;
        afr->second_pose_valid = true;
        afr->second_time = afr->frame_time;
    }
    const auto now = GetTickCount64();
    if (now >= afr->next_report) {
        afr->next_report = now + 1000;
        std::size_t queued{};
        std::uint64_t views{}, unknown{};
        std::array<std::uint64_t, 2> decided{};
        {
            auto& feed = uevr_camera_feed();
            std::scoped_lock feed_lock(feed.mutex);
            queued = feed.queue.size(); views = feed.views; unknown = feed.unknown_eye; decided = feed.phase.decided();
        }
        // 1403: a = stage; b = reconstructions << 32 | refusals; c = inserted
        // frames << 40 | camera views << 16 | (views of unknown eye & 0xff) << 8
        // | queued; result = views told left << 32 | views told right.
        xrfg::bridge_flight_logger().event(xrfg::BridgeFlightOperation::luke_afw_stage,
            static_cast<std::int64_t>((decided[0] << 32) | (decided[1] & 0xffffffffu)), 1403,
            (afr->reconstructions << 32) | (afr->refusals & 0xffffffffu),
            (afr->inserted << 40) | ((views & 0xffffff) << 16) | ((unknown & 0xff) << 8) | (queued & 0xff));
    }
}
