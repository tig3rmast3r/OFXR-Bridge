#include "foveated_openxr_layer.hpp"

#include "xrfg/implicit_layer.hpp"

#include <windows.h>
#include <psapi.h>

#include <openxr/openxr.h>
#include <openxr/openxr_loader_negotiation.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace xrfg::foveated {
namespace {

constexpr char kLayerName[] = "XR_APILAYER_OFXR_foveated";
constexpr XrVersion kLayerApiVersion = XR_MAKE_VERSION(1, 0, 0);
constexpr char kEyeGazeProfilePath[] = "/interaction_profiles/ext/eye_gaze_interaction";
constexpr char kEyeGazePosePath[] = "/user/eyes_ext/input/gaze_ext/pose";

struct InstanceDispatch {
    XrInstance instance{XR_NULL_HANDLE};
    PFN_xrGetInstanceProcAddr next_get_proc_addr{};
    PFN_xrDestroyInstance destroy_instance{};
    PFN_xrGetSystemProperties get_system_properties{};
    PFN_xrCreateSession create_session{};
    PFN_xrDestroySession destroy_session{};
    PFN_xrCreateSwapchain create_swapchain{};
    PFN_xrDestroySwapchain destroy_swapchain{};
    PFN_xrLocateViews locate_views{};
    PFN_xrEndFrame end_frame{};

    // XR_EXT_eye_gaze_interaction action & space plumbing
    PFN_xrStringToPath string_to_path{};
    PFN_xrCreateActionSet create_action_set{};
    PFN_xrDestroyActionSet destroy_action_set{};
    PFN_xrCreateAction create_action{};
    PFN_xrDestroyAction destroy_action{};
    PFN_xrCreateActionSpace create_action_space{};
    PFN_xrCreateReferenceSpace create_reference_space{};
    PFN_xrDestroySpace destroy_space{};
    PFN_xrSuggestInteractionProfileBindings suggest_bindings{};
    PFN_xrAttachSessionActionSets attach_action_sets{};
    PFN_xrSyncActions sync_actions{};
    PFN_xrLocateSpace locate_space{};
    PFN_xrPollEvent poll_event{};

    bool eye_gaze_ext_enabled{};
    std::atomic_bool app_suggested_bindings{false};
    std::mutex gaze_bindings_mutex;
    std::atomic_bool gaze_bindings_suggested{false};
    XrActionSet gaze_action_set{XR_NULL_HANDLE};
    XrAction gaze_action{XR_NULL_HANDLE};
    XrPath eye_gaze_profile_path{XR_NULL_PATH};
    XrPath eye_gaze_pose_path{XR_NULL_PATH};
};

struct SessionRecord {
    std::shared_ptr<InstanceDispatch> dispatch;
    std::mutex mutex;
    bool system_supports_gaze{};
    bool gaze_attached{};
    bool app_attached_action_sets{};
    std::atomic_bool app_actions_attached{false};
    bool app_called_sync_actions{};
    bool lazy_attach_attempted{};
    bool view_orient_probed{};
    bool standalone_synced{};
    XrSpace gaze_space{XR_NULL_HANDLE};
    XrSpace view_space{XR_NULL_HANDLE};
    std::uint64_t end_frame_count{};
    std::uint64_t frame_counter{1u};
    std::uint64_t last_synced_frame{};
    std::uint64_t last_app_sync_frame{};
};

struct LayerGlobals {
    std::mutex mutex;
    std::unordered_map<XrInstance, std::shared_ptr<InstanceDispatch>> instances;
    std::unordered_map<XrSession, std::shared_ptr<SessionRecord>> sessions;
    std::unordered_map<XrSwapchain, std::array<std::uint32_t, 2>> swapchain_dims;
    XrEyeGeometry geometry{};
    bool projection_fov_seen{};
    bool projection_views_parallel{};
    bool app_sub_image_pushed{};
    RuntimeConfig config{};
    std::array<GazeFilterState, 2> region_gaze_filter{};
    std::atomic_bool layer_negotiated{false};
    std::atomic_bool foveated_active{false};
    std::atomic_bool eye_tracking_requested{false};
    std::atomic_uint8_t fov_captured_mask{0};
};

// Leaked intentionally so no static destructor runs under Windows loader lock.
LayerGlobals& globals() {
    static auto* g = new LayerGlobals();
    return *g;
}

template <class Fn>
bool load_xr_fn(
    PFN_xrGetInstanceProcAddr get_proc,
    XrInstance instance,
    const char* name,
    Fn& out) noexcept {
    PFN_xrVoidFunction fn = nullptr;
    if (!get_proc || XR_FAILED(get_proc(instance, name, &fn)) || !fn) {
        out = nullptr;
        return false;
    }
    out = reinterpret_cast<Fn>(fn);
    return true;
}

std::filesystem::path current_layer_directory() noexcept {
    try {
        HMODULE module = nullptr;
        if (!GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&current_layer_directory),
                &module) ||
            !module) {
            return {};
        }
        wchar_t path[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(module, path, MAX_PATH);
        if (len == 0 || len >= MAX_PATH) return {};
        return std::filesystem::path(path).parent_path();
    } catch (...) {
        return {};
    }
}

void recompute_optical_centers_locked() noexcept {
    const bool use_cant = globals().geometry.eye_orient_valid && !globals().projection_views_parallel;
    if (globals().geometry.eye_orient_valid) globals().geometry.gaze_diag_flags |= (1u << 6);
    else globals().geometry.gaze_diag_flags &= ~(1u << 6);
    if (globals().projection_views_parallel) globals().geometry.gaze_diag_flags |= (1u << 7);
    else globals().geometry.gaze_diag_flags &= ~(1u << 7);
    for (int e = 0; e < 2; ++e) {
        const auto idx = static_cast<std::size_t>(e);
        if (!globals().geometry.fov[idx].valid) continue;
        const EyeOpticalCenter center = optical_center_from_fov_and_orientation(
            globals().geometry.fov[idx],
            globals().geometry.eye_orient_view[idx],
            use_cant);
        if (center.valid) {
            globals().geometry.optical[idx] = center;
        }
    }
}

void update_eye_fov(int eye, const XrFovf& fov, bool from_projection) noexcept {
    if (eye < 0 || eye > 1) return;
    const EyeOpticalCenter raw = optical_center_from_fov(
        fov.angleLeft, fov.angleRight, fov.angleUp, fov.angleDown);
    if (!raw.valid) return;
    std::scoped_lock lock(globals().mutex);
    // Once xrEndFrame has submitted real projection layers, its per-eye FOV is
    // the authoritative projection rendered into the swapchain (e.g. Luke Ross
    // renders symmetrically even when xrLocateViews returns an asymmetric HMD
    // FOV). Letting xrLocateViews overwrite it back causes optical-center
    // ping-ponging every frame.
    if (!from_projection && globals().projection_fov_seen) return;
    if (from_projection) globals().projection_fov_seen = true;
    globals().geometry.fov[static_cast<std::size_t>(eye)] = EyeFovAngles{
        fov.angleLeft, fov.angleRight, fov.angleUp, fov.angleDown, true};
    recompute_optical_centers_locked();
    globals().fov_captured_mask.fetch_or(
        static_cast<std::uint8_t>((1u << eye) | (from_projection ? 4u : 0u)),
        std::memory_order_release);
}

void update_projection_parallel_hint(const XrQuaternionf& q0, const XrQuaternionf& q1) noexcept {
    const double n0 = std::sqrt(double(q0.x)*q0.x + double(q0.y)*q0.y + double(q0.z)*q0.z + double(q0.w)*q0.w);
    const double n1 = std::sqrt(double(q1.x)*q1.x + double(q1.y)*q1.y + double(q1.z)*q1.z + double(q1.w)*q1.w);
    if (!(n0 > 1e-4) || !(n1 > 1e-4)) return;
    const double dot = std::abs(
        (double(q0.x)*q1.x + double(q0.y)*q1.y + double(q0.z)*q1.z + double(q0.w)*q1.w) / (n0 * n1));
    // |dot(q0, q1)| > 0.9999 corresponds to < ~1.6 deg relative cant between eyes
    // (parallel-projection rendering such as Luke Ross or parallel-projection mode).
    const bool parallel = (dot > 0.9999);
    std::scoped_lock lock(globals().mutex);
    if (globals().projection_views_parallel != parallel) {
        globals().projection_views_parallel = parallel;
        recompute_optical_centers_locked();
    }
}

void update_sub_images_from_projection(
    const XrSwapchainSubImage& sub0,
    const XrSwapchainSubImage& sub1) noexcept {
    std::scoped_lock lock(globals().mutex);
    if (globals().app_sub_image_pushed) return;
    const auto it0 = globals().swapchain_dims.find(sub0.swapchain);
    const auto it1 = globals().swapchain_dims.find(sub1.swapchain);
    if (it0 == globals().swapchain_dims.end() || it1 == globals().swapchain_dims.end()) return;
    const std::uint32_t sw0 = it0->second[0];
    const std::uint32_t sh0 = it0->second[1];
    const std::uint32_t sw1 = it1->second[0];
    const std::uint32_t sh1 = it1->second[1];
    const bool same_sc = (sub0.swapchain == sub1.swapchain) && (sub0.imageArrayIndex == sub1.imageArrayIndex);
    const std::uint32_t half_w = sw0 / 2u;
    const bool sbs = is_sbs_projection_subimages(
        same_sc, sw0,
        sub0.imageRect.offset.x, sub0.imageRect.extent.width,
        sub1.imageRect.offset.x, sub1.imageRect.extent.width);
    const std::uint32_t eye0_w = sbs ? half_w : sw0;
    const std::uint32_t eye1_w = sbs ? half_w : sw1;
    const std::uint32_t eye1_ox = sbs ? half_w : 0u;
    const EyeSubImageRect r0 = make_eye_sub_image_rect(
        sub0.imageRect.offset.x, sub0.imageRect.offset.y,
        sub0.imageRect.extent.width, sub0.imageRect.extent.height,
        eye0_w, sh0, 0u, 0u);
    const EyeSubImageRect r1 = make_eye_sub_image_rect(
        sub1.imageRect.offset.x, sub1.imageRect.offset.y,
        sub1.imageRect.extent.width, sub1.imageRect.extent.height,
        eye1_w, sh1, eye1_ox, 0u);
    if (r0.valid) globals().geometry.sub_image[0] = r0;
    if (r1.valid) globals().geometry.sub_image[1] = r1;
}

std::shared_ptr<InstanceDispatch> find_instance(XrInstance instance) noexcept {
    std::scoped_lock lock(globals().mutex);
    const auto it = globals().instances.find(instance);
    return it == globals().instances.end() ? nullptr : it->second;
}

std::shared_ptr<SessionRecord> find_session(XrSession session) noexcept {
    std::scoped_lock lock(globals().mutex);
    const auto it = globals().sessions.find(session);
    return it == globals().sessions.end() ? nullptr : it->second;
}

void setup_instance_gaze_actions(InstanceDispatch& d) noexcept {
    if (!d.eye_gaze_ext_enabled ||
        !d.string_to_path || !d.create_action_set || !d.create_action || !d.suggest_bindings) {
        return;
    }
    if (XR_FAILED(d.string_to_path(d.instance, kEyeGazeProfilePath, &d.eye_gaze_profile_path)) ||
        XR_FAILED(d.string_to_path(d.instance, kEyeGazePosePath, &d.eye_gaze_pose_path))) {
        return;
    }

    XrActionSetCreateInfo asci{XR_TYPE_ACTION_SET_CREATE_INFO};
    std::strncpy(asci.actionSetName, "ofxr_foveated_gaze", sizeof(asci.actionSetName) - 1);
    std::strncpy(asci.localizedActionSetName, "OFXR Foveated Eye Gaze", sizeof(asci.localizedActionSetName) - 1);
    asci.priority = 0;
    if (XR_FAILED(d.create_action_set(d.instance, &asci, &d.gaze_action_set)) ||
        d.gaze_action_set == XR_NULL_HANDLE) {
        d.gaze_action_set = XR_NULL_HANDLE;
        return;
    }

    XrActionCreateInfo aci{XR_TYPE_ACTION_CREATE_INFO};
    std::strncpy(aci.actionName, "eye_gaze", sizeof(aci.actionName) - 1);
    std::strncpy(aci.localizedActionName, "Eye Gaze", sizeof(aci.localizedActionName) - 1);
    aci.actionType = XR_ACTION_TYPE_POSE_INPUT;
    if (XR_FAILED(d.create_action(d.gaze_action_set, &aci, &d.gaze_action)) ||
        d.gaze_action == XR_NULL_HANDLE) {
        if (d.destroy_action_set) d.destroy_action_set(d.gaze_action_set);
        d.gaze_action_set = XR_NULL_HANDLE;
        d.gaze_action = XR_NULL_HANDLE;
        return;
    }
    // Defer xrSuggestInteractionProfileBindings until action sets are actually
    // attached. Suggesting bindings during xrCreateInstance causes runtimes to
    // emit XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED before apps like
    // OpenComposite call xrAttachSessionActionSets, crashing their
    // xrGetCurrentInteractionProfile() handler with XR_ERROR_ACTIONSET_NOT_ATTACHED.
}

void ensure_gaze_bindings_suggested(InstanceDispatch& d) noexcept {
    if (d.gaze_bindings_suggested.load(std::memory_order_acquire)) return;
    if (!d.suggest_bindings ||
        d.gaze_action == XR_NULL_HANDLE ||
        d.eye_gaze_profile_path == XR_NULL_PATH ||
        d.eye_gaze_pose_path == XR_NULL_PATH) {
        return;
    }
    std::scoped_lock lock(d.gaze_bindings_mutex);
    if (d.gaze_bindings_suggested.load(std::memory_order_relaxed)) return;
    XrActionSuggestedBinding binding{d.gaze_action, d.eye_gaze_pose_path};
    XrInteractionProfileSuggestedBinding suggested{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    suggested.interactionProfile = d.eye_gaze_profile_path;
    suggested.countSuggestedBindings = 1;
    suggested.suggestedBindings = &binding;
    const XrResult r = d.suggest_bindings(d.instance, &suggested);
    if (XR_SUCCEEDED(r) || r == XR_ERROR_ACTIONSETS_ALREADY_ATTACHED) {
        d.gaze_bindings_suggested.store(true, std::memory_order_release);
    }
}

void cleanup_session_gaze(SessionRecord& rec) noexcept {
    std::scoped_lock lock(rec.mutex);
    if (rec.dispatch && rec.dispatch->destroy_space) {
        if (rec.gaze_space != XR_NULL_HANDLE) {
            rec.dispatch->destroy_space(rec.gaze_space);
            rec.gaze_space = XR_NULL_HANDLE;
        }
        if (rec.view_space != XR_NULL_HANDLE) {
            rec.dispatch->destroy_space(rec.view_space);
            rec.view_space = XR_NULL_HANDLE;
        }
    }
}

void probe_static_view_orientations_locked(
    XrSession session,
    SessionRecord& rec,
    XrTime display_time) noexcept {
    if (rec.view_orient_probed || display_time <= 0 ||
        rec.view_space == XR_NULL_HANDLE || !rec.dispatch || !rec.dispatch->locate_views) {
        return;
    }
    XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
    li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    li.displayTime = display_time;
    li.space = rec.view_space;
    XrViewState vs{XR_TYPE_VIEW_STATE};
    XrView views[2]{{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
    uint32_t count = 0;
    if (XR_SUCCEEDED(rec.dispatch->locate_views(session, &li, &vs, 2, &count, views)) && count >= 2 &&
        (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) != 0) {
        rec.view_orient_probed = true;
        std::scoped_lock glock(globals().mutex);
        for (int e = 0; e < 2; ++e) {
            const auto& q = views[e].pose.orientation;
            globals().geometry.eye_orient_view[static_cast<std::size_t>(e)] = {q.x, q.y, q.z, q.w};
        }
        globals().geometry.eye_orient_valid = true;
        recompute_optical_centers_locked();
    }
}

void ensure_static_view_orientations(
    XrSession session,
    SessionRecord& rec,
    XrTime display_time) noexcept {
    if (display_time <= 0) return;
    std::scoped_lock lock(rec.mutex);
    probe_static_view_orientations_locked(session, rec, display_time);
}

void poll_eye_gaze_if_needed(
    XrSession session,
    SessionRecord& rec,
    XrTime display_time) noexcept {
    if (!globals().eye_tracking_requested.load(std::memory_order_acquire)) return;
    if (display_time <= 0) return;

    auto& d = *rec.dispatch;
    if (!d.locate_space) return;

    std::scoped_lock lock(rec.mutex);
    if (!rec.system_supports_gaze ||
        rec.gaze_space == XR_NULL_HANDLE ||
        rec.view_space == XR_NULL_HANDLE) {
        return;
    }

    // Cache static canted eye orientations relative to VIEW space once.
    probe_static_view_orientations_locked(session, rec, display_time);

    // Non-controller apps (e.g. Luke Ross R.E.A.L. VR) never call
    // xrSuggestInteractionProfileBindings or xrAttachSessionActionSets.
    // Never lazily attach on apps that suggest controller bindings, or we would
    // lock the session before the app attaches its own controller action sets.
    const bool app_uses_openxr_actions =
        rec.app_attached_action_sets ||
        rec.app_called_sync_actions ||
        d.app_suggested_bindings.load(std::memory_order_acquire);
    if (!rec.gaze_attached && !rec.lazy_attach_attempted && !app_uses_openxr_actions &&
        rec.end_frame_count >= 30u && d.attach_action_sets && d.gaze_action_set != XR_NULL_HANDLE) {
        rec.lazy_attach_attempted = true;
        ensure_gaze_bindings_suggested(d);
        XrSessionActionSetsAttachInfo ai{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
        ai.countActionSets = 1;
        ai.actionSets = &d.gaze_action_set;
        const XrResult ar = d.attach_action_sets(session, &ai);
        if (XR_SUCCEEDED(ar)) {
            rec.gaze_attached = true;
        }
    }

    // Track whether the app is actively syncing its own OpenXR action sets.
    // Per OpenXR 1.0, xrSyncActions replaces the active action set list — so if
    // the app is calling xrSyncActions (motion controllers active), we piggyback
    // inside fov_sync_actions and never call standalone xrSyncActions.
    // However, gamepad-only UEVR / REFramework titles often attach controller
    // action sets at startup and then never call xrSyncActions when no motion
    // controllers are active; after 30 frames without an app sync we sync our
    // gaze action set ourselves (and immediately yield back if the app syncs).
    const bool app_synced_recently =
        rec.app_called_sync_actions &&
        rec.frame_counter >= rec.last_app_sync_frame &&
        (rec.frame_counter - rec.last_app_sync_frame) < 30u;

    auto publish_diag = [&](XrResult locate_res, XrSpaceLocationFlags loc_flags) noexcept {
        std::scoped_lock glock(globals().mutex);
        std::uint32_t flags = 0u;
        if (d.eye_gaze_ext_enabled) flags |= (1u << 0);
        if (rec.system_supports_gaze) flags |= (1u << 1);
        if (rec.gaze_attached) flags |= (1u << 2);
        if (rec.app_attached_action_sets) flags |= (1u << 3);
        if (app_synced_recently) flags |= (1u << 4);
        if (rec.standalone_synced) flags |= (1u << 5);
        if (globals().geometry.eye_orient_valid) flags |= (1u << 6);
        if (globals().projection_views_parallel) flags |= (1u << 7);
        globals().geometry.gaze_diag_flags = flags;
        globals().geometry.gaze_last_locate_result = static_cast<std::int32_t>(locate_res);
        globals().geometry.gaze_last_location_flags = static_cast<std::uint64_t>(loc_flags);
    };

    if (!rec.gaze_attached) {
        publish_diag(XR_ERROR_ACTIONSET_NOT_ATTACHED, 0);
        return;
    }

    if (!app_synced_recently && (!app_uses_openxr_actions || rec.end_frame_count >= 30u) &&
        rec.last_synced_frame != rec.frame_counter && d.sync_actions && d.gaze_action_set != XR_NULL_HANDLE) {
        XrActiveActionSet active{d.gaze_action_set, XR_NULL_PATH};
        XrActionsSyncInfo si{XR_TYPE_ACTIONS_SYNC_INFO};
        si.countActiveActionSets = 1;
        si.activeActionSets = &active;
        if (XR_SUCCEEDED(d.sync_actions(session, &si))) {
            rec.standalone_synced = true;
        }
        rec.last_synced_frame = rec.frame_counter;
    } else if (app_synced_recently) {
        rec.standalone_synced = false;
    }

    XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
    const XrResult lr = d.locate_space(rec.gaze_space, rec.view_space, display_time, &loc);
    publish_diag(lr, loc.locationFlags);
    if (XR_SUCCEEDED(lr) && (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) != 0) {
        const bool tracked = (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT) != 0;
        const GazeRay ray = gaze_direction_from_quaternion(
            loc.pose.orientation.x,
            loc.pose.orientation.y,
            loc.pose.orientation.z,
            loc.pose.orientation.w,
            tracked);
        if (ray.valid) {
            std::scoped_lock glock(globals().mutex);
            globals().geometry.gaze = ray;
            if (ray.tracked) {
                globals().geometry.gaze_sample_ms = GetTickCount64();
            }
            return;
        }
    }

    // Mark untracked when locate_space fails or eye tracker loses lock (e.g. during a blink).
    std::scoped_lock glock(globals().mutex);
    globals().geometry.gaze.tracked = false;
}

XRAPI_ATTR XrResult XRAPI_CALL fov_destroy_instance(XrInstance instance) {
    try {
        std::shared_ptr<InstanceDispatch> dispatch;
        std::vector<std::shared_ptr<SessionRecord>> orphaned_sessions;
        {
            std::scoped_lock lock(globals().mutex);
            const auto it = globals().instances.find(instance);
            if (it != globals().instances.end()) {
                dispatch = it->second;
                globals().instances.erase(it);
            }
            for (auto sit = globals().sessions.begin(); sit != globals().sessions.end();) {
                if (sit->second && sit->second->dispatch == dispatch) {
                    orphaned_sessions.push_back(sit->second);
                    sit = globals().sessions.erase(sit);
                } else {
                    ++sit;
                }
            }
        }
        for (auto& rec : orphaned_sessions) {
            cleanup_session_gaze(*rec);
        }
        if (dispatch) {
            if (dispatch->gaze_action != XR_NULL_HANDLE && dispatch->destroy_action) {
                dispatch->destroy_action(dispatch->gaze_action);
                dispatch->gaze_action = XR_NULL_HANDLE;
            }
            if (dispatch->gaze_action_set != XR_NULL_HANDLE && dispatch->destroy_action_set) {
                dispatch->destroy_action_set(dispatch->gaze_action_set);
                dispatch->gaze_action_set = XR_NULL_HANDLE;
            }
        }
        if (!dispatch || !dispatch->destroy_instance) return XR_ERROR_HANDLE_INVALID;
        return dispatch->destroy_instance(instance);
    } catch (...) {
        return XR_ERROR_RUNTIME_FAILURE;
    }
}

XRAPI_ATTR XrResult XRAPI_CALL fov_create_session(
    XrInstance instance,
    const XrSessionCreateInfo* create_info,
    XrSession* session) {
    try {
        const auto dispatch = find_instance(instance);
        if (!dispatch || !dispatch->create_session) return XR_ERROR_HANDLE_INVALID;
        const XrResult result = dispatch->create_session(instance, create_info, session);
        if (XR_SUCCEEDED(result) && session && *session != XR_NULL_HANDLE) {
            auto rec = std::make_shared<SessionRecord>();
            rec->dispatch = dispatch;

            // Query hardware/runtime support for XR_EXT_eye_gaze_interaction on this systemId.
            bool system_supports_gaze = false;
            if (dispatch->eye_gaze_ext_enabled && create_info && dispatch->get_system_properties) {
                XrSystemEyeGazeInteractionPropertiesEXT gaze_props{
                    XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT};
                XrSystemProperties sys_props{XR_TYPE_SYSTEM_PROPERTIES};
                sys_props.next = &gaze_props;
                if (XR_SUCCEEDED(dispatch->get_system_properties(instance, create_info->systemId, &sys_props))) {
                    system_supports_gaze = (gaze_props.supportsEyeGazeInteraction == XR_TRUE);
                }
            }

            // Always create VIEW reference space so Fixed mode can also probe static
            // canted eye orientations (e.g. Pimax / Sboys3 large rotation) even when
            // eye tracking is unsupported or disabled.
            if (dispatch->create_reference_space) {
                XrReferenceSpaceCreateInfo rsci{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
                rsci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
                rsci.poseInReferenceSpace.orientation.w = 1.0f;
                static_cast<void>(dispatch->create_reference_space(*session, &rsci, &rec->view_space));
            }

            if (system_supports_gaze &&
                dispatch->gaze_action != XR_NULL_HANDLE &&
                dispatch->create_action_space &&
                rec->view_space != XR_NULL_HANDLE) {
                XrActionSpaceCreateInfo asci{XR_TYPE_ACTION_SPACE_CREATE_INFO};
                asci.action = dispatch->gaze_action;
                asci.subactionPath = XR_NULL_PATH;
                asci.poseInActionSpace.orientation.w = 1.0f;

                if (XR_SUCCEEDED(dispatch->create_action_space(*session, &asci, &rec->gaze_space))) {
                    rec->system_supports_gaze = true;
                } else {
                    rec->gaze_space = XR_NULL_HANDLE;
                }
            }

            std::scoped_lock lock(globals().mutex);
            globals().sessions[*session] = rec;
            globals().geometry.eye_tracking_supported = rec->system_supports_gaze;
        }
        return result;
    } catch (...) {
        return XR_ERROR_RUNTIME_FAILURE;
    }
}

XRAPI_ATTR XrResult XRAPI_CALL fov_destroy_session(XrSession session) {
    try {
        std::shared_ptr<SessionRecord> rec;
        {
            std::scoped_lock lock(globals().mutex);
            const auto it = globals().sessions.find(session);
            if (it != globals().sessions.end()) {
                rec = it->second;
                globals().sessions.erase(it);
            }
            if (globals().sessions.empty()) {
                globals().projection_fov_seen = false;
                globals().projection_views_parallel = false;
                globals().app_sub_image_pushed = false;
                globals().geometry.sub_image = {};
                globals().swapchain_dims.clear();
                globals().fov_captured_mask.store(0, std::memory_order_release);
            }
        }
        if (rec) cleanup_session_gaze(*rec);
        if (!rec || !rec->dispatch || !rec->dispatch->destroy_session) return XR_ERROR_HANDLE_INVALID;
        return rec->dispatch->destroy_session(session);
    } catch (...) {
        return XR_ERROR_RUNTIME_FAILURE;
    }
}

XRAPI_ATTR XrResult XRAPI_CALL fov_create_swapchain(
    XrSession session,
    const XrSwapchainCreateInfo* create_info,
    XrSwapchain* swapchain) {
    try {
        const auto rec = find_session(session);
        if (!rec || !rec->dispatch || !rec->dispatch->create_swapchain) return XR_ERROR_HANDLE_INVALID;
        const XrResult result = rec->dispatch->create_swapchain(session, create_info, swapchain);
        if (XR_SUCCEEDED(result) && create_info && swapchain && *swapchain != XR_NULL_HANDLE &&
            create_info->width > 0 && create_info->height > 0) {
            std::scoped_lock lock(globals().mutex);
            globals().swapchain_dims[*swapchain] = {create_info->width, create_info->height};
        }
        return result;
    } catch (...) {
        return XR_ERROR_RUNTIME_FAILURE;
    }
}

XRAPI_ATTR XrResult XRAPI_CALL fov_destroy_swapchain(XrSwapchain swapchain) {
    try {
        PFN_xrDestroySwapchain next_destroy = nullptr;
        {
            std::scoped_lock lock(globals().mutex);
            globals().swapchain_dims.erase(swapchain);
            for (const auto& [inst, disp] : globals().instances) {
                (void)inst;
                if (disp && disp->destroy_swapchain) {
                    next_destroy = disp->destroy_swapchain;
                    break;
                }
            }
        }
        if (!next_destroy) return XR_ERROR_HANDLE_INVALID;
        return next_destroy(swapchain);
    } catch (...) {
        return XR_ERROR_RUNTIME_FAILURE;
    }
}

XRAPI_ATTR XrResult XRAPI_CALL fov_suggest_bindings(
    XrInstance instance,
    const XrInteractionProfileSuggestedBinding* suggested_bindings) {
    try {
        const auto dispatch = find_instance(instance);
        if (!dispatch || !dispatch->suggest_bindings) return XR_ERROR_HANDLE_INVALID;
        if (suggested_bindings && suggested_bindings->countSuggestedBindings > 0) {
            dispatch->app_suggested_bindings.store(true, std::memory_order_release);
        }
        // If the app itself suggests bindings for eye_gaze_interaction, keep our binding attached too.
        if (suggested_bindings &&
            dispatch->gaze_action != XR_NULL_HANDLE &&
            dispatch->eye_gaze_profile_path != XR_NULL_PATH &&
            suggested_bindings->interactionProfile == dispatch->eye_gaze_profile_path) {
            std::vector<XrActionSuggestedBinding> merged;
            merged.reserve(suggested_bindings->countSuggestedBindings + 1u);
            bool already_present = false;
            if (suggested_bindings->suggestedBindings) {
                for (uint32_t i = 0; i < suggested_bindings->countSuggestedBindings; ++i) {
                    const auto& b = suggested_bindings->suggestedBindings[i];
                    if (b.action == dispatch->gaze_action) already_present = true;
                    merged.push_back(b);
                }
            }
            if (!already_present) {
                merged.push_back(XrActionSuggestedBinding{dispatch->gaze_action, dispatch->eye_gaze_pose_path});
            }
            XrInteractionProfileSuggestedBinding copy = *suggested_bindings;
            copy.countSuggestedBindings = static_cast<uint32_t>(merged.size());
            copy.suggestedBindings = merged.data();
            const XrResult r = dispatch->suggest_bindings(instance, &copy);
            if (XR_SUCCEEDED(r)) {
                std::scoped_lock lock(dispatch->gaze_bindings_mutex);
                dispatch->gaze_bindings_suggested.store(true, std::memory_order_release);
                return r;
            }
        }
        return dispatch->suggest_bindings(instance, suggested_bindings);
    } catch (...) {
        return XR_ERROR_RUNTIME_FAILURE;
    }
}

XRAPI_ATTR XrResult XRAPI_CALL fov_attach_action_sets(
    XrSession session,
    const XrSessionActionSetsAttachInfo* attach_info) {
    try {
        const auto rec = find_session(session);
        if (!rec || !rec->dispatch || !rec->dispatch->attach_action_sets) return XR_ERROR_HANDLE_INVALID;
        auto& d = *rec->dispatch;
        {
            std::scoped_lock lock(rec->mutex);
            rec->app_attached_action_sets = true;
            rec->lazy_attach_attempted = true;
        }

        if (attach_info && rec->system_supports_gaze && d.gaze_action_set != XR_NULL_HANDLE) {
            ensure_gaze_bindings_suggested(d);
            std::vector<XrActionSet> merged;
            merged.reserve(attach_info->countActionSets + 1u);
            bool already_present = false;
            if (attach_info->actionSets) {
                for (uint32_t i = 0; i < attach_info->countActionSets; ++i) {
                    if (attach_info->actionSets[i] == d.gaze_action_set) already_present = true;
                    merged.push_back(attach_info->actionSets[i]);
                }
            }
            if (!already_present) merged.push_back(d.gaze_action_set);
            XrSessionActionSetsAttachInfo copy = *attach_info;
            copy.countActionSets = static_cast<uint32_t>(merged.size());
            copy.actionSets = merged.data();
            const XrResult r = d.attach_action_sets(session, &copy);
            if (XR_SUCCEEDED(r)) {
                rec->app_actions_attached.store(true, std::memory_order_release);
                std::scoped_lock lock(rec->mutex);
                rec->gaze_attached = true;
                rec->lazy_attach_attempted = true;
                return r;
            }
        }
        const XrResult r = d.attach_action_sets(session, attach_info);
        if (XR_SUCCEEDED(r)) {
            rec->app_actions_attached.store(true, std::memory_order_release);
        }
        return r;
    } catch (...) {
        return XR_ERROR_RUNTIME_FAILURE;
    }
}

XRAPI_ATTR XrResult XRAPI_CALL fov_poll_event(
    XrInstance instance,
    XrEventDataBuffer* event_data) {
    try {
        const auto dispatch = find_instance(instance);
        if (!dispatch || !dispatch->poll_event) return XR_ERROR_HANDLE_INVALID;
        if (!event_data) return dispatch->poll_event(instance, event_data);
        const void* orig_next = event_data->next;
        constexpr int kMaxSkippedEvents = 64;
        for (int skipped = 0; skipped < kMaxSkippedEvents; ++skipped) {
            const XrResult r = dispatch->poll_event(instance, event_data);
            if (r != XR_SUCCESS ||
                event_data->type != XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED) {
                return r;
            }
            const auto* ipc =
                reinterpret_cast<const XrEventDataInteractionProfileChanged*>(event_data);
            const auto rec = find_session(ipc->session);
            if (rec && rec->app_actions_attached.load(std::memory_order_acquire)) {
                return r;
            }
            // Skip premature or stale INTERACTION_PROFILE_CHANGED events for
            // destroyed sessions or sessions where the app has not yet attached
            // action sets (e.g. OpenComposite on startup or session restart).
            event_data->type = XR_TYPE_EVENT_DATA_BUFFER;
            event_data->next = orig_next;
        }
        return dispatch->poll_event(instance, event_data);
    } catch (...) {
        return XR_ERROR_RUNTIME_FAILURE;
    }
}

XRAPI_ATTR XrResult XRAPI_CALL fov_sync_actions(
    XrSession session,
    const XrActionsSyncInfo* sync_info) {
    try {
        const auto rec = find_session(session);
        if (!rec || !rec->dispatch || !rec->dispatch->sync_actions) return XR_ERROR_HANDLE_INVALID;
        auto& d = *rec->dispatch;

        bool piggyback = false;
        {
            std::scoped_lock lock(rec->mutex);
            rec->app_called_sync_actions = true;
            rec->last_app_sync_frame = rec->frame_counter;
            if (sync_info &&
                globals().eye_tracking_requested.load(std::memory_order_acquire) &&
                d.gaze_action_set != XR_NULL_HANDLE) {
                piggyback = rec->gaze_attached;
            }
        }
        if (piggyback) {
            std::vector<XrActiveActionSet> merged;
            merged.reserve(sync_info->countActiveActionSets + 1u);
            bool already_present = false;
            if (sync_info->activeActionSets) {
                for (uint32_t i = 0; i < sync_info->countActiveActionSets; ++i) {
                    if (sync_info->activeActionSets[i].actionSet == d.gaze_action_set) already_present = true;
                    merged.push_back(sync_info->activeActionSets[i]);
                }
            }
            if (!already_present) merged.push_back(XrActiveActionSet{d.gaze_action_set, XR_NULL_PATH});
            XrActionsSyncInfo copy = *sync_info;
            copy.countActiveActionSets = static_cast<uint32_t>(merged.size());
            copy.activeActionSets = merged.data();
            const XrResult r = d.sync_actions(session, &copy);
            if (XR_SUCCEEDED(r)) {
                std::scoped_lock lock(rec->mutex);
                rec->last_synced_frame = rec->frame_counter;
                return r;
            }
        }
        return d.sync_actions(session, sync_info);
    } catch (...) {
        return XR_ERROR_RUNTIME_FAILURE;
    }
}

XRAPI_ATTR XrResult XRAPI_CALL fov_locate_views(
    XrSession session,
    const XrViewLocateInfo* view_locate_info,
    XrViewState* view_state,
    uint32_t view_capacity_input,
    uint32_t* view_count_output,
    XrView* views) {
    try {
        const auto rec = find_session(session);
        if (!rec || !rec->dispatch || !rec->dispatch->locate_views) return XR_ERROR_HANDLE_INVALID;
        const XrResult result = rec->dispatch->locate_views(
            session, view_locate_info, view_state, view_capacity_input, view_count_output, views);
        if (XR_SUCCEEDED(result) && view_locate_info &&
            view_locate_info->viewConfigurationType == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO &&
            views && view_count_output && *view_count_output >= 2 && view_capacity_input >= 2) {
            const bool fov_active = globals().foveated_active.load(std::memory_order_acquire);
            if (fov_active || (globals().fov_captured_mask.load(std::memory_order_acquire) & 3u) != 3u) {
                update_eye_fov(0, views[0].fov, false);
                update_eye_fov(1, views[1].fov, false);
                ensure_static_view_orientations(session, *rec, view_locate_info->displayTime);
            }
            if (globals().eye_tracking_requested.load(std::memory_order_acquire)) {
                poll_eye_gaze_if_needed(session, *rec, view_locate_info->displayTime);
            }
        }
        return result;
    } catch (...) {
        return XR_ERROR_RUNTIME_FAILURE;
    }
}

XRAPI_ATTR XrResult XRAPI_CALL fov_end_frame(
    XrSession session,
    const XrFrameEndInfo* frame_end_info) {
    try {
        const auto rec = find_session(session);
        if (!rec || !rec->dispatch || !rec->dispatch->end_frame) return XR_ERROR_HANDLE_INVALID;
        const bool fov_active = globals().foveated_active.load(std::memory_order_acquire);
        if ((fov_active || globals().fov_captured_mask.load(std::memory_order_acquire) != 7u) &&
            frame_end_info && frame_end_info->layers) {
            for (uint32_t i = 0; i < frame_end_info->layerCount; ++i) {
                const auto* header = frame_end_info->layers[i];
                if (!header || header->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
                const auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(header);
                if (proj->viewCount >= 2 && proj->views) {
                    update_projection_parallel_hint(proj->views[0].pose.orientation, proj->views[1].pose.orientation);
                    update_eye_fov(0, proj->views[0].fov, true);
                    update_eye_fov(1, proj->views[1].fov, true);
                    update_sub_images_from_projection(proj->views[0].subImage, proj->views[1].subImage);
                    break;
                }
            }
        }
        if (fov_active && frame_end_info && frame_end_info->displayTime > 0) {
            ensure_static_view_orientations(session, *rec, frame_end_info->displayTime);
        }
        if (globals().eye_tracking_requested.load(std::memory_order_acquire)) {
            if (frame_end_info && frame_end_info->displayTime > 0) {
                poll_eye_gaze_if_needed(session, *rec, frame_end_info->displayTime);
            }
            std::scoped_lock lock(rec->mutex);
            ++rec->end_frame_count;
            ++rec->frame_counter;
        }
        return rec->dispatch->end_frame(session, frame_end_info);
    } catch (...) {
        return XR_ERROR_RUNTIME_FAILURE;
    }
}

[[nodiscard]] FARPROC loader_export(HMODULE module, const char* name) noexcept {
    __try {
        return GetProcAddress(module, name);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

[[nodiscard]] bool enumerate_loader_modules(
    HMODULE* modules, DWORD capacity, DWORD* bytes) noexcept {
    __try {
        return K32EnumProcessModules(GetCurrentProcess(), modules, capacity, bytes) != FALSE;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

[[nodiscard]] PFN_xrGetInstanceProcAddr find_loader_get_instance_proc_addr() {
    const auto loader_entry = [](HMODULE module) noexcept -> PFN_xrGetInstanceProcAddr {
        if (module == nullptr ||
            loader_export(module, "xrNegotiateLoaderApiLayerInterface") != nullptr ||
            loader_export(module, "xrNegotiateLoaderRuntimeInterface") != nullptr ||
            loader_export(module, "xrEnumerateApiLayerProperties") == nullptr) {
            return nullptr;
        }
        return reinterpret_cast<PFN_xrGetInstanceProcAddr>(
            loader_export(module, "xrGetInstanceProcAddr"));
    };
    if (const auto entry = loader_entry(GetModuleHandleW(L"openxr_loader.dll"))) {
        return entry;
    }
    std::vector<HMODULE> modules(256);
    DWORD bytes = 0;
    if (!enumerate_loader_modules(
            modules.data(), static_cast<DWORD>(modules.size() * sizeof(HMODULE)), &bytes)) {
        return nullptr;
    }
    if (bytes > modules.size() * sizeof(HMODULE)) {
        modules.resize(bytes / sizeof(HMODULE));
        if (!enumerate_loader_modules(
                modules.data(), static_cast<DWORD>(modules.size() * sizeof(HMODULE)), &bytes)) {
            return nullptr;
        }
    }
    const std::size_t count =
        std::min(modules.size(), static_cast<std::size_t>(bytes / sizeof(HMODULE)));
    for (std::size_t index = 0; index < count; ++index) {
        if (const auto entry = loader_entry(modules[index])) {
            return entry;
        }
    }
    return nullptr;
}

XrResult resolve_global_function(const char* name, PFN_xrVoidFunction* function) {
    if (std::strcmp(name, "xrEnumerateInstanceExtensionProperties") != 0 &&
        std::strcmp(name, "xrEnumerateApiLayerProperties") != 0) {
        return XR_ERROR_FUNCTION_UNSUPPORTED;
    }
    const PFN_xrGetInstanceProcAddr loader = find_loader_get_instance_proc_addr();
    if (loader == nullptr) {
        return XR_ERROR_FUNCTION_UNSUPPORTED;
    }
    const XrResult result = loader(XR_NULL_HANDLE, name, function);
    if (XR_FAILED(result) || *function == nullptr) {
        *function = nullptr;
        return XR_ERROR_FUNCTION_UNSUPPORTED;
    }
    return XR_SUCCESS;
}

// Walk nextInfo bottom-up so the runtime's own enumerator is queried before
// any intermediate layer (which may return openxr_loader.dll's non-reentrant
// trampoline during xrCreateInstance), and probe each candidate before use.
[[nodiscard]] PFN_xrEnumerateInstanceExtensionProperties resolve_enumerate_instance_extensions(
    const XrApiLayerCreateInfo* layer_info) {
    const auto probe = [](PFN_xrEnumerateInstanceExtensionProperties candidate) noexcept -> bool {
        if (candidate == nullptr) {
            return false;
        }
        uint32_t count = 0;
        return XR_SUCCEEDED(candidate(nullptr, 0, &count, nullptr)) && count > 0;
    };

    std::array<const XrApiLayerNextInfo*, 32> nodes{};
    std::size_t node_count = 0;
    for (const XrApiLayerNextInfo* node = layer_info ? layer_info->nextInfo : nullptr;
         node != nullptr && node_count < nodes.size();
         node = node->next) {
        if (node->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO ||
            node->structVersion < XR_API_LAYER_NEXT_INFO_STRUCT_VERSION ||
            node->structSize < sizeof(XrApiLayerNextInfo) ||
            node->nextGetInstanceProcAddr == nullptr) {
            break;
        }
        nodes[node_count++] = node;
    }

    for (std::size_t index = node_count; index > 0; --index) {
        PFN_xrEnumerateInstanceExtensionProperties fn = nullptr;
        if (XR_SUCCEEDED(nodes[index - 1]->nextGetInstanceProcAddr(
                XR_NULL_HANDLE,
                "xrEnumerateInstanceExtensionProperties",
                reinterpret_cast<PFN_xrVoidFunction*>(&fn))) &&
            probe(fn)) {
            return fn;
        }
    }

    PFN_xrVoidFunction global_fn = nullptr;
    if (XR_SUCCEEDED(resolve_global_function(
            "xrEnumerateInstanceExtensionProperties", &global_fn))) {
        const auto fn =
            reinterpret_cast<PFN_xrEnumerateInstanceExtensionProperties>(global_fn);
        if (probe(fn)) {
            return fn;
        }
    }
    return nullptr;
}

XRAPI_ATTR XrResult XRAPI_CALL fov_get_instance_proc_addr(
    XrInstance instance,
    const char* name,
    PFN_xrVoidFunction* function) {
    try {
        if (!name || !function) return XR_ERROR_VALIDATION_FAILURE;
        *function = nullptr;
        if (std::strcmp(name, "xrGetInstanceProcAddr") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&fov_get_instance_proc_addr);
            return XR_SUCCESS;
        }
        if (instance == XR_NULL_HANDLE) {
            return resolve_global_function(name, function);
        }
        const auto dispatch = find_instance(instance);
        if (!dispatch || !dispatch->next_get_proc_addr) return XR_ERROR_HANDLE_INVALID;
        if (std::strcmp(name, "xrDestroyInstance") == 0 && dispatch->destroy_instance) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&fov_destroy_instance);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrCreateSession") == 0 && dispatch->create_session) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&fov_create_session);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrDestroySession") == 0 && dispatch->destroy_session) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&fov_destroy_session);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrCreateSwapchain") == 0 && dispatch->create_swapchain) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&fov_create_swapchain);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrDestroySwapchain") == 0 && dispatch->destroy_swapchain) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&fov_destroy_swapchain);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrSuggestInteractionProfileBindings") == 0 && dispatch->suggest_bindings) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&fov_suggest_bindings);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrAttachSessionActionSets") == 0 && dispatch->attach_action_sets) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&fov_attach_action_sets);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrSyncActions") == 0 && dispatch->sync_actions) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&fov_sync_actions);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrPollEvent") == 0 && dispatch->poll_event) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&fov_poll_event);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrLocateViews") == 0 && dispatch->locate_views) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&fov_locate_views);
            return XR_SUCCESS;
        }
        if (std::strcmp(name, "xrEndFrame") == 0 && dispatch->end_frame) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&fov_end_frame);
            return XR_SUCCESS;
        }
        return dispatch->next_get_proc_addr(instance, name, function);
    } catch (...) {
        return XR_ERROR_RUNTIME_FAILURE;
    }
}

XRAPI_ATTR XrResult XRAPI_CALL fov_create_api_layer_instance(
    const XrInstanceCreateInfo* create_info,
    const XrApiLayerCreateInfo* layer_info,
    XrInstance* instance) {
    try {
        if (!create_info || !layer_info || !instance ||
            layer_info->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO ||
            layer_info->structVersion < XR_API_LAYER_CREATE_INFO_STRUCT_VERSION ||
            layer_info->structSize < sizeof(XrApiLayerCreateInfo) ||
            !layer_info->nextInfo ||
            layer_info->nextInfo->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO ||
            layer_info->nextInfo->structVersion < XR_API_LAYER_NEXT_INFO_STRUCT_VERSION ||
            layer_info->nextInfo->structSize < sizeof(XrApiLayerNextInfo) ||
            std::strcmp(layer_info->nextInfo->layerName, kLayerName) != 0 ||
            !layer_info->nextInfo->nextGetInstanceProcAddr ||
            !layer_info->nextInfo->nextCreateApiLayerInstance) {
            return XR_ERROR_INITIALIZATION_FAILED;
        }

        const PFN_xrGetInstanceProcAddr next_get_proc =
            layer_info->nextInfo->nextGetInstanceProcAddr;
        const PFN_xrCreateApiLayerInstance next_create =
            layer_info->nextInfo->nextCreateApiLayerInstance;

        // Check whether runtime advertises XR_EXT_eye_gaze_interaction.
        bool eye_gaze_advertised = false;
        if (const PFN_xrEnumerateInstanceExtensionProperties enumerate_ext =
                resolve_enumerate_instance_extensions(layer_info)) {
            uint32_t count = 0;
            if (XR_SUCCEEDED(enumerate_ext(nullptr, 0, &count, nullptr)) && count > 0) {
                std::vector<XrExtensionProperties> props(count, XrExtensionProperties{XR_TYPE_EXTENSION_PROPERTIES});
                if (XR_SUCCEEDED(enumerate_ext(nullptr, count, &count, props.data()))) {
                    for (const auto& ext : props) {
                        if (std::strcmp(ext.extensionName, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME) == 0) {
                            eye_gaze_advertised = true;
                            break;
                        }
                    }
                }
            }
        }

        bool app_requested_eye_gaze = false;
        if (create_info->enabledExtensionNames) {
            for (uint32_t i = 0; i < create_info->enabledExtensionCount; ++i) {
                const char* name = create_info->enabledExtensionNames[i];
                if (name && std::strcmp(name, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME) == 0) {
                    app_requested_eye_gaze = true;
                    break;
                }
            }
        }

        XrApiLayerCreateInfo next_info = *layer_info;
        next_info.nextInfo = layer_info->nextInfo->next;

        XrInstance created = XR_NULL_HANDLE;
        XrResult result = XR_ERROR_INITIALIZATION_FAILED;
        bool eye_gaze_ext_enabled = app_requested_eye_gaze;

        if (eye_gaze_advertised && !app_requested_eye_gaze) {
            std::vector<const char*> exts;
            exts.reserve(create_info->enabledExtensionCount + 1u);
            if (create_info->enabledExtensionNames) {
                for (uint32_t i = 0; i < create_info->enabledExtensionCount; ++i) {
                    exts.push_back(create_info->enabledExtensionNames[i]);
                }
            }
            exts.push_back(XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);
            XrInstanceCreateInfo modified = *create_info;
            modified.enabledExtensionCount = static_cast<uint32_t>(exts.size());
            modified.enabledExtensionNames = exts.data();

            result = next_create(&modified, &next_info, &created);
            if (XR_SUCCEEDED(result)) {
                eye_gaze_ext_enabled = true;
            } else {
                // Automatic safe fallback: retry unmodified create_info so no runtime can fail startup.
                created = XR_NULL_HANDLE;
                eye_gaze_ext_enabled = false;
                result = next_create(create_info, &next_info, &created);
            }
        } else {
            result = next_create(create_info, &next_info, &created);
        }
        if (XR_FAILED(result)) return result;

        auto dispatch = std::make_shared<InstanceDispatch>();
        dispatch->instance = created;
        dispatch->next_get_proc_addr = next_get_proc;
        dispatch->eye_gaze_ext_enabled = eye_gaze_ext_enabled;
        static_cast<void>(load_xr_fn(next_get_proc, created, "xrDestroyInstance", dispatch->destroy_instance));
        static_cast<void>(load_xr_fn(next_get_proc, created, "xrGetSystemProperties", dispatch->get_system_properties));
        static_cast<void>(load_xr_fn(next_get_proc, created, "xrCreateSession", dispatch->create_session));
        static_cast<void>(load_xr_fn(next_get_proc, created, "xrDestroySession", dispatch->destroy_session));
        static_cast<void>(load_xr_fn(next_get_proc, created, "xrCreateSwapchain", dispatch->create_swapchain));
        static_cast<void>(load_xr_fn(next_get_proc, created, "xrDestroySwapchain", dispatch->destroy_swapchain));
        static_cast<void>(load_xr_fn(next_get_proc, created, "xrLocateViews", dispatch->locate_views));
        static_cast<void>(load_xr_fn(next_get_proc, created, "xrEndFrame", dispatch->end_frame));
        static_cast<void>(load_xr_fn(next_get_proc, created, "xrCreateReferenceSpace", dispatch->create_reference_space));
        static_cast<void>(load_xr_fn(next_get_proc, created, "xrDestroySpace", dispatch->destroy_space));

        if (eye_gaze_ext_enabled) {
            static_cast<void>(load_xr_fn(next_get_proc, created, "xrStringToPath", dispatch->string_to_path));
            static_cast<void>(load_xr_fn(next_get_proc, created, "xrCreateActionSet", dispatch->create_action_set));
            static_cast<void>(load_xr_fn(next_get_proc, created, "xrDestroyActionSet", dispatch->destroy_action_set));
            static_cast<void>(load_xr_fn(next_get_proc, created, "xrCreateAction", dispatch->create_action));
            static_cast<void>(load_xr_fn(next_get_proc, created, "xrDestroyAction", dispatch->destroy_action));
            static_cast<void>(load_xr_fn(next_get_proc, created, "xrCreateActionSpace", dispatch->create_action_space));
            static_cast<void>(load_xr_fn(next_get_proc, created, "xrSuggestInteractionProfileBindings", dispatch->suggest_bindings));
            static_cast<void>(load_xr_fn(next_get_proc, created, "xrAttachSessionActionSets", dispatch->attach_action_sets));
            static_cast<void>(load_xr_fn(next_get_proc, created, "xrSyncActions", dispatch->sync_actions));
            static_cast<void>(load_xr_fn(next_get_proc, created, "xrLocateSpace", dispatch->locate_space));
            static_cast<void>(load_xr_fn(next_get_proc, created, "xrPollEvent", dispatch->poll_event));
            setup_instance_gaze_actions(*dispatch);
        }

        {
            std::scoped_lock lock(globals().mutex);
            globals().instances[created] = std::move(dispatch);
            globals().geometry.eye_tracking_supported = eye_gaze_ext_enabled;
        }
        *instance = created;
        return result;
    } catch (...) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }
}

void api_configure(const RuntimeConfig* config) noexcept {
    bool region_only = false;
    bool dlss_enabled = false;
    int mode = 0;
    RuntimeConfig copy{};
    bool has_copy = false;
    if (config && config->size >= offsetof(RuntimeConfig, elliptical_mask) + sizeof(config->elliptical_mask)) {
        const std::size_t copy_bytes = std::min<std::size_t>(config->size, sizeof(RuntimeConfig));
        std::memcpy(&copy, config, copy_bytes);
        copy.size = sizeof(RuntimeConfig);
        region_only = config->size >= offsetof(RuntimeConfig, region_tracking_only) + sizeof(config->region_tracking_only) &&
            copy.region_tracking_only;
        copy.region_tracking_only = region_only;
        const bool swap_eyes = config->size >= offsetof(RuntimeConfig, swap_eyes) + sizeof(config->swap_eyes) &&
            copy.swap_eyes;
        copy.swap_eyes = swap_eyes;
        dlss_enabled = copy.enabled;
        mode = copy.mode;
        has_copy = true;
        std::scoped_lock lock(globals().mutex);
        const bool swap_changed = globals().config.swap_eyes != copy.swap_eyes;
        globals().config = copy;
        if ((!dlss_enabled && !region_only) || mode != 1 || swap_changed) {
            globals().region_gaze_filter = {};
        }
    }
    const RuntimeConfig* forward_cfg = has_copy ? &copy : config;
    d3d12_configure(forward_cfg);
    d3d11_configure(forward_cfg);
    vulkan_configure(forward_cfg);
    const bool any_foveated = dlss_enabled || region_only;
    globals().foveated_active.store(any_foveated, std::memory_order_release);
    set_eye_tracking_requested(any_foveated && mode == 1);
}

void api_query_status(RuntimeTelemetry* out) noexcept {
    if (!out || out->size < sizeof(RuntimeTelemetry)) return;
    RuntimeTelemetry d12{}, d11{}, vk{};
    d12.size = sizeof(RuntimeTelemetry);
    d11.size = sizeof(RuntimeTelemetry);
    vk.size = sizeof(RuntimeTelemetry);
    d3d12_query_status(&d12);
    d3d11_query_status(&d11);
    vulkan_query_status(&vk);

    // Pick whichever graphics backend is actively running (or most recently evaluated).
    const RuntimeTelemetry* best = &d12;
    auto prefer = [&](const RuntimeTelemetry& cand) {
        if (cand.active && !best->active) { best = &cand; return; }
        if (cand.active == best->active) {
            if (cand.evaluations > best->evaluations) { best = &cand; return; }
            if (cand.evaluations == best->evaluations && cand.fallback && !best->fallback) {
                best = &cand;
                return;
            }
            if (cand.evaluations == best->evaluations && !best->message[0] && cand.message[0]) {
                best = &cand;
            }
        }
    };
    prefer(d11);
    prefer(vk);
    *out = *best;

    const auto geom = current_xr_eye_geometry();
    out->layer_loaded = true;
    out->optical_center_valid = geom.optical[0].valid || geom.optical[1].valid;
    out->eye_tracking_supported = geom.eye_tracking_supported;
    const ULONGLONG now = GetTickCount64();
    const bool fresh_gaze = geom.gaze.valid && geom.gaze_sample_ms != 0 &&
                            now >= geom.gaze_sample_ms && (now - geom.gaze_sample_ms) <= kGazeBlinkHoldMs;
    if (!out->active && fresh_gaze) {
        // Also reflect live eye tracking & gaze position when previewing before DLSS runs.
        out->eye_tracking_active = true;
        const EyeProjectionInfo empty_proj{};
        const auto uv = project_gaze_to_eye_uv(
            geom.gaze, geom.fov[0], geom.eye_orient_view[0], geom.eye_orient_valid, false, empty_proj);
        if (uv.valid) {
            out->gaze_u = uv.u;
            out->gaze_v = uv.v;
        }
    }
}

void api_shutdown() noexcept {
    d3d12_shutdown();
    d3d11_shutdown();
    vulkan_shutdown();
}

bool api_query_eye_region(
    int eye_index,
    float out_disp_bounds[4],
    float out_feather_uv[2],
    bool* out_elliptical) noexcept {
    if (!out_disp_bounds || !out_feather_uv) return false;
    RuntimeConfig cfg{};
    XrEyeGeometry geom{};
    const int base_eye = (eye_index == 1) ? 1 : 0;
    {
        std::scoped_lock lock(globals().mutex);
        cfg = globals().config;
        geom = globals().geometry;
    }
    if (!cfg.enabled && !cfg.region_tracking_only) return false;
    const int eye = cfg.swap_eyes ? (base_eye ^ 1) : base_eye;
    const float bw = std::clamp(cfg.center_width, 0.20f, 0.90f);
    const float bh = std::clamp(cfg.center_height, 0.20f, 0.90f);
    const float trans = std::clamp(cfg.transition, 0.02f, 0.25f);
    const float off_x = std::clamp(cfg.offset_x, -0.25f, 0.25f);
    const float off_y = std::clamp(cfg.offset_y, -0.25f, 0.25f);
    const auto& opt = geom.optical[static_cast<std::size_t>(eye)];
    const float fb_u = (cfg.use_optical_center && opt.valid) ? opt.u : 0.5f;
    const float fb_v = (cfg.use_optical_center && opt.valid) ? opt.v : 0.5f;
    float cu = fb_u;
    float cv = fb_v;

    if (cfg.mode == 1) {
        const ULONGLONG now = GetTickCount64();
        const bool fresh_gaze = geom.gaze.valid && geom.gaze.tracked &&
            geom.gaze_sample_ms != 0 && now >= geom.gaze_sample_ms &&
            (now - geom.gaze_sample_ms) <= kGazeBlinkHoldMs;
        EyeOpticalCenter raw_gaze{};
        if (fresh_gaze) {
            const EyeProjectionInfo empty_proj{};
            raw_gaze = project_gaze_to_eye_uv(
                geom.gaze, geom.fov[static_cast<std::size_t>(eye)],
                geom.eye_orient_view[static_cast<std::size_t>(eye)],
                geom.eye_orient_valid, false, empty_proj);
        }
        EyeOpticalCenter filtered{};
        {
            std::scoped_lock lock(globals().mutex);
            filtered = filter_gaze_uv(
                globals().region_gaze_filter[static_cast<std::size_t>(eye)],
                raw_gaze.u, raw_gaze.v,
                fresh_gaze && raw_gaze.valid,
                fb_u, fb_v,
                cfg.gaze_smoothing,
                now);
        }
        cu = std::clamp(filtered.u + off_x, 0.05f, 0.95f);
        cv = std::clamp(filtered.v + off_y, 0.05f, 0.95f);
    } else {
        const float signed_x = (eye == 0) ? off_x : -off_x;
        cu = std::clamp(cu + signed_x, 0.05f, 0.95f);
        cv = std::clamp(cv + off_y, 0.05f, 0.95f);
    }

    const float half_w = bw * 0.5f;
    const float half_h = bh * 0.5f;
    const float x0 = std::clamp(cu - half_w, 0.0f, 1.0f - bw);
    const float y0 = std::clamp(cv - half_h, 0.0f, 1.0f - bh);
    const float x1 = std::min(1.0f, x0 + bw);
    const float y1 = std::min(1.0f, y0 + bh);
    out_disp_bounds[0] = x0;
    out_disp_bounds[1] = y0;
    out_disp_bounds[2] = x1;
    out_disp_bounds[3] = y1;
    out_feather_uv[0] = std::clamp(trans * (x1 - x0), 0.002f, 0.45f * (x1 - x0));
    out_feather_uv[1] = std::clamp(trans * (y1 - y0), 0.002f, 0.45f * (y1 - y0));
    map_fov_bounds_to_eye_buffer(
        out_disp_bounds, out_feather_uv, geom.sub_image[static_cast<std::size_t>(eye)]);
    if (out_elliptical) *out_elliptical = cfg.elliptical_mask;
    return true;
}

void api_update_projection_subimage(
    int eye_index,
    std::int32_t rect_x, std::int32_t rect_y,
    std::int32_t rect_w, std::int32_t rect_h,
    std::uint32_t eye_tex_w, std::uint32_t eye_tex_h,
    std::uint32_t eye_origin_x, std::uint32_t eye_origin_y) noexcept {
    if (eye_index != 0 && eye_index != 1) return;
    const EyeSubImageRect rect = make_eye_sub_image_rect(
        rect_x, rect_y, rect_w, rect_h, eye_tex_w, eye_tex_h, eye_origin_x, eye_origin_y);
    if (!rect.valid) return;
    std::scoped_lock lock(globals().mutex);
    globals().app_sub_image_pushed = true;
    globals().geometry.sub_image[static_cast<std::size_t>(eye_index)] = rect;
}

bool api_query_eye_optical_center(int eye_index, float out_uv[2]) noexcept {
    if (!out_uv || (eye_index != 0 && eye_index != 1)) return false;
    EyeOpticalCenter opt{};
    EyeSubImageRect sub{};
    {
        std::scoped_lock lock(globals().mutex);
        const int eye = globals().config.swap_eyes ? (eye_index ^ 1) : eye_index;
        const auto idx = static_cast<std::size_t>(eye);
        opt = globals().geometry.optical[idx];
        sub = globals().geometry.sub_image[idx];
    }
    if (!opt.valid) return false;
    const EyeOpticalCenter mapped = map_fov_uv_to_eye_buffer(opt, sub);
    if (!mapped.valid) return false;
    out_uv[0] = mapped.u;
    out_uv[1] = mapped.v;
    return true;
}

const ApiV1 kExportedApi{
    kApiVersion,
    sizeof(ApiV1),
    &api_configure,
    &api_query_status,
    &d3d12_on_create,
    &d3d12_on_release,
    &d3d12_evaluate,
    &d3d12_begin_baseline_timing,
    &d3d12_end_baseline_timing,
    &d3d11_on_create,
    &d3d11_on_release,
    &d3d11_evaluate,
    &d3d11_begin_baseline_timing,
    &d3d11_end_baseline_timing,
    &vulkan_on_create,
    &vulkan_on_release,
    &vulkan_evaluate,
    &vulkan_begin_baseline_timing,
    &vulkan_end_baseline_timing,
    &api_shutdown,
    &api_query_eye_region,
    &api_update_projection_subimage,
    &api_query_eye_optical_center,
};

} // namespace

XrEyeGeometry current_xr_eye_geometry() noexcept {
    std::scoped_lock lock(globals().mutex);
    return globals().geometry;
}

void set_eye_tracking_requested(bool requested) noexcept {
    globals().eye_tracking_requested.store(requested, std::memory_order_release);
}

} // namespace xrfg::foveated

extern "C" {

XRAPI_ATTR XrResult XRAPI_CALL xrNegotiateLoaderApiLayerInterface(
    const XrNegotiateLoaderInfo* loader_info,
    const char* layer_name,
    XrNegotiateApiLayerRequest* layer_request) {
    try {
        if (!loader_info || !layer_request || !layer_name ||
            std::strcmp(layer_name, xrfg::foveated::kLayerName) != 0 ||
            loader_info->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO ||
            loader_info->structVersion != XR_LOADER_INFO_STRUCT_VERSION ||
            loader_info->structSize != sizeof(XrNegotiateLoaderInfo) ||
            layer_request->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST ||
            layer_request->structVersion != XR_API_LAYER_INFO_STRUCT_VERSION ||
            layer_request->structSize != sizeof(XrNegotiateApiLayerRequest) ||
            loader_info->minInterfaceVersion > XR_CURRENT_LOADER_API_LAYER_VERSION ||
            loader_info->maxInterfaceVersion < XR_CURRENT_LOADER_API_LAYER_VERSION) {
            return XR_ERROR_INITIALIZATION_FAILED;
        }

        const std::wstring executable = xrfg::implicit_layer::current_executable_name();
        if (xrfg::implicit_layer::executable_is_excluded(
                executable,
                xrfg::implicit_layer::read_excluded_processes(
                    xrfg::foveated::current_layer_directory()))) {
            return XR_ERROR_INITIALIZATION_FAILED;
        }

        if (xrfg::implicit_layer::ManualArmControl(
                xrfg::foveated::current_layer_directory()).stop_requested()) {
            return XR_ERROR_INITIALIZATION_FAILED;
        }

        layer_request->layerInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
        layer_request->layerApiVersion = xrfg::foveated::kLayerApiVersion;
        layer_request->getInstanceProcAddr = &xrfg::foveated::fov_get_instance_proc_addr;
        layer_request->createApiLayerInstance = &xrfg::foveated::fov_create_api_layer_instance;
        xrfg::foveated::globals().layer_negotiated.store(true, std::memory_order_release);
        return XR_SUCCESS;
    } catch (...) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }
}

const xrfg::foveated::ApiV1* OFXR_GetFoveatedApiV1() noexcept {
    return &xrfg::foveated::kExportedApi;
}

} // extern "C"
