#include "foveated_openxr_layer.hpp"

#include "xrfg/implicit_layer.hpp"

#include <windows.h>

#include <openxr/openxr.h>
#include <openxr/openxr_loader_negotiation.h>

#include <atomic>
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

struct InstanceDispatch {
    PFN_xrGetInstanceProcAddr next_get_proc_addr{};
    PFN_xrDestroyInstance destroy_instance{};
    PFN_xrCreateSession create_session{};
    PFN_xrDestroySession destroy_session{};
    PFN_xrLocateViews locate_views{};
    PFN_xrEndFrame end_frame{};
};

struct LayerGlobals {
    std::mutex mutex;
    std::unordered_map<XrInstance, std::shared_ptr<InstanceDispatch>> instances;
    std::unordered_map<XrSession, std::shared_ptr<InstanceDispatch>> sessions;
    XrEyeGeometry geometry{};
    std::atomic_bool layer_negotiated{false};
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

void update_eye_fov(int eye, const XrFovf& fov) noexcept {
    if (eye < 0 || eye > 1) return;
    const EyeOpticalCenter center = optical_center_from_fov(
        fov.angleLeft, fov.angleRight, fov.angleUp, fov.angleDown);
    if (!center.valid) return;
    std::scoped_lock lock(globals().mutex);
    globals().geometry.optical[static_cast<std::size_t>(eye)] = center;
}

std::shared_ptr<InstanceDispatch> find_instance(XrInstance instance) noexcept {
    std::scoped_lock lock(globals().mutex);
    const auto it = globals().instances.find(instance);
    return it == globals().instances.end() ? nullptr : it->second;
}

std::shared_ptr<InstanceDispatch> find_session(XrSession session) noexcept {
    std::scoped_lock lock(globals().mutex);
    const auto it = globals().sessions.find(session);
    return it == globals().sessions.end() ? nullptr : it->second;
}

XRAPI_ATTR XrResult XRAPI_CALL fov_destroy_instance(XrInstance instance) {
    try {
        std::shared_ptr<InstanceDispatch> dispatch;
        {
            std::scoped_lock lock(globals().mutex);
            const auto it = globals().instances.find(instance);
            if (it != globals().instances.end()) {
                dispatch = it->second;
                globals().instances.erase(it);
            }
            for (auto sit = globals().sessions.begin(); sit != globals().sessions.end();) {
                if (sit->second == dispatch) sit = globals().sessions.erase(sit);
                else ++sit;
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
            std::scoped_lock lock(globals().mutex);
            globals().sessions[*session] = dispatch;
        }
        return result;
    } catch (...) {
        return XR_ERROR_RUNTIME_FAILURE;
    }
}

XRAPI_ATTR XrResult XRAPI_CALL fov_destroy_session(XrSession session) {
    try {
        std::shared_ptr<InstanceDispatch> dispatch;
        {
            std::scoped_lock lock(globals().mutex);
            const auto it = globals().sessions.find(session);
            if (it != globals().sessions.end()) {
                dispatch = it->second;
                globals().sessions.erase(it);
            }
        }
        if (!dispatch || !dispatch->destroy_session) return XR_ERROR_HANDLE_INVALID;
        return dispatch->destroy_session(session);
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
        const auto dispatch = find_session(session);
        if (!dispatch || !dispatch->locate_views) return XR_ERROR_HANDLE_INVALID;
        const XrResult result = dispatch->locate_views(
            session, view_locate_info, view_state, view_capacity_input, view_count_output, views);
        if (XR_SUCCEEDED(result) && view_locate_info &&
            view_locate_info->viewConfigurationType == XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO &&
            views && view_count_output && *view_count_output >= 2 && view_capacity_input >= 2) {
            update_eye_fov(0, views[0].fov);
            update_eye_fov(1, views[1].fov);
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
        const auto dispatch = find_session(session);
        if (!dispatch || !dispatch->end_frame) return XR_ERROR_HANDLE_INVALID;
        if (frame_end_info && frame_end_info->layers) {
            for (uint32_t i = 0; i < frame_end_info->layerCount; ++i) {
                const auto* header = frame_end_info->layers[i];
                if (!header || header->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
                const auto* proj = reinterpret_cast<const XrCompositionLayerProjection*>(header);
                if (proj->viewCount >= 2 && proj->views) {
                    update_eye_fov(0, proj->views[0].fov);
                    update_eye_fov(1, proj->views[1].fov);
                    break;
                }
            }
        }
        return dispatch->end_frame(session, frame_end_info);
    } catch (...) {
        return XR_ERROR_RUNTIME_FAILURE;
    }
}

XRAPI_ATTR XrResult XRAPI_CALL fov_get_instance_proc_addr(
    XrInstance instance,
    const char* name,
    PFN_xrVoidFunction* function) {
    try {
        if (!name || !function) return XR_ERROR_VALIDATION_FAILURE;
        if (instance == XR_NULL_HANDLE) return XR_ERROR_HANDLE_INVALID;
        const auto dispatch = find_instance(instance);
        if (!dispatch || !dispatch->next_get_proc_addr) return XR_ERROR_HANDLE_INVALID;

        if (std::strcmp(name, "xrGetInstanceProcAddr") == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&fov_get_instance_proc_addr);
            return XR_SUCCESS;
        }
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

        // Probe read-only whether runtime advertises XR_EXT_eye_gaze_interaction (for Phase 2 status).
        bool eye_gaze_advertised = false;
        PFN_xrEnumerateInstanceExtensionProperties enumerate_ext = nullptr;
        if (load_xr_fn(next_get_proc, XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", enumerate_ext)) {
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

        XrApiLayerCreateInfo next_info = *layer_info;
        next_info.nextInfo = layer_info->nextInfo->next;

        XrInstance created = XR_NULL_HANDLE;
        const XrResult result = next_create(create_info, &next_info, &created);
        if (XR_FAILED(result)) return result;

        auto dispatch = std::make_shared<InstanceDispatch>();
        dispatch->next_get_proc_addr = next_get_proc;
        static_cast<void>(load_xr_fn(next_get_proc, created, "xrDestroyInstance", dispatch->destroy_instance));
        static_cast<void>(load_xr_fn(next_get_proc, created, "xrCreateSession", dispatch->create_session));
        static_cast<void>(load_xr_fn(next_get_proc, created, "xrDestroySession", dispatch->destroy_session));
        static_cast<void>(load_xr_fn(next_get_proc, created, "xrLocateViews", dispatch->locate_views));
        static_cast<void>(load_xr_fn(next_get_proc, created, "xrEndFrame", dispatch->end_frame));

        {
            std::scoped_lock lock(globals().mutex);
            globals().instances[created] = std::move(dispatch);
            globals().geometry.eye_tracking_supported = eye_gaze_advertised;
        }
        *instance = created;
        return result;
    } catch (...) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }
}

void api_query_status(RuntimeTelemetry* out) noexcept {
    if (!out || out->size < sizeof(RuntimeTelemetry)) return;
    d3d12_query_status(out);
    const auto geom = current_xr_eye_geometry();
    out->layer_loaded = true;
    out->optical_center_valid = geom.optical[0].valid || geom.optical[1].valid;
    out->eye_tracking_supported = geom.eye_tracking_supported;
}

const ApiV1 kExportedApi{
    kApiVersion,
    sizeof(ApiV1),
    &d3d12_configure,
    &api_query_status,
    &d3d12_on_create,
    &d3d12_on_release,
    &d3d12_evaluate,
    &d3d12_begin_baseline_timing,
    &d3d12_end_baseline_timing,
    &d3d12_shutdown,
};

} // namespace

XrEyeGeometry current_xr_eye_geometry() noexcept {
    std::scoped_lock lock(globals().mutex);
    return globals().geometry;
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
