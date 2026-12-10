#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>

#ifndef XR_USE_GRAPHICS_API_D3D11
#define XR_USE_GRAPHICS_API_D3D11
#endif
#ifndef XR_USE_GRAPHICS_API_D3D12
#define XR_USE_GRAPHICS_API_D3D12
#endif

#include <openxr/openxr.h>
#include <openxr/openxr_loader_negotiation.h>
#include <openxr/openxr_platform.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace {

constexpr char kBridgeLayerName[] = "XR_APILAYER_OFXRBridge";
constexpr char kFoveatedLayerName[] = "XR_APILAYER_OFXR_foveated";
constexpr char kBrokenLayerName[] = "XR_APILAYER_TEST_broken";
constexpr char kReentrantLayerName[] = "XR_APILAYER_TEST_reentrant";
constexpr char kWorkingLayerName[] = "XR_APILAYER_TEST_working";
constexpr char kVulkanEnable2ExtensionName[] = "XR_KHR_vulkan_enable2";

struct FakeRuntimeState {
    std::vector<std::string> last_enabled_extensions;
    std::uint32_t create_calls{};
    std::uint32_t destroy_calls{};
    std::uintptr_t next_instance_id{0x1000};
};

FakeRuntimeState g_runtime{};

XRAPI_ATTR XrResult XRAPI_CALL fake_enumerate_extensions(
    const char* /*layer_name*/,
    std::uint32_t property_capacity_input,
    std::uint32_t* property_count_output,
    XrExtensionProperties* properties) {
    static constexpr const char* kExtensions[] = {
        XR_KHR_D3D11_ENABLE_EXTENSION_NAME,
        XR_KHR_D3D12_ENABLE_EXTENSION_NAME,
        kVulkanEnable2ExtensionName,
        XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME,
        XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME,
    };
    const std::uint32_t count = static_cast<std::uint32_t>(std::size(kExtensions));
    if (property_count_output == nullptr) {
        return XR_ERROR_VALIDATION_FAILURE;
    }
    *property_count_output = count;
    if (property_capacity_input == 0) {
        return XR_SUCCESS;
    }
    if (property_capacity_input < count || properties == nullptr) {
        return XR_ERROR_SIZE_INSUFFICIENT;
    }
    for (std::uint32_t i = 0; i < count; ++i) {
        properties[i] = XrExtensionProperties{XR_TYPE_EXTENSION_PROPERTIES};
        strncpy_s(properties[i].extensionName, kExtensions[i], _TRUNCATE);
        properties[i].extensionVersion = 1;
    }
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL fake_destroy_instance(XrInstance /*instance*/) {
    ++g_runtime.destroy_calls;
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL fake_get_instance_properties(
    XrInstance /*instance*/,
    XrInstanceProperties* props) {
    if (!props) return XR_ERROR_VALIDATION_FAILURE;
    props->type = XR_TYPE_INSTANCE_PROPERTIES;
    props->runtimeVersion = XR_MAKE_VERSION(1, 0, 0);
    strncpy_s(props->runtimeName, "OFXR Test Runtime", _TRUNCATE);
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL fake_stub_success() {
    return XR_SUCCESS;
}

XRAPI_ATTR XrResult XRAPI_CALL fake_get_instance_proc_addr(
    XrInstance instance,
    const char* name,
    PFN_xrVoidFunction* function) {
    if (!name || !function) return XR_ERROR_VALIDATION_FAILURE;
    *function = nullptr;
    if (std::strcmp(name, "xrGetInstanceProcAddr") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(&fake_get_instance_proc_addr);
        return XR_SUCCESS;
    }
    if (std::strcmp(name, "xrEnumerateInstanceExtensionProperties") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(&fake_enumerate_extensions);
        return XR_SUCCESS;
    }
    if (instance == XR_NULL_HANDLE) {
        return XR_ERROR_FUNCTION_UNSUPPORTED;
    }
    if (std::strcmp(name, "xrDestroyInstance") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(&fake_destroy_instance);
        return XR_SUCCESS;
    }
    if (std::strcmp(name, "xrGetInstanceProperties") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(&fake_get_instance_properties);
        return XR_SUCCESS;
    }
    static constexpr const char* kStubbed[] = {
        "xrCreateSession",
        "xrDestroySession",
        "xrBeginSession",
        "xrEndSession",
        "xrWaitFrame",
        "xrBeginFrame",
        "xrEndFrame",
        "xrCreateSwapchain",
        "xrDestroySwapchain",
        "xrEnumerateSwapchainImages",
        "xrAcquireSwapchainImage",
        "xrWaitSwapchainImage",
        "xrReleaseSwapchainImage",
        "xrGetD3D12GraphicsRequirementsKHR",
        "xrConvertTimeToWin32PerformanceCounterKHR",
        "xrConvertWin32PerformanceCounterToTimeKHR",
    };
    for (const char* stub : kStubbed) {
        if (std::strcmp(name, stub) == 0) {
            *function = reinterpret_cast<PFN_xrVoidFunction>(&fake_stub_success);
            return XR_SUCCESS;
        }
    }
    return XR_ERROR_FUNCTION_UNSUPPORTED;
}

XRAPI_ATTR XrResult XRAPI_CALL fake_create_api_layer_instance(
    const XrInstanceCreateInfo* create_info,
    const XrApiLayerCreateInfo* /*layer_info*/,
    XrInstance* instance) {
    if (!create_info || !instance) return XR_ERROR_VALIDATION_FAILURE;
    ++g_runtime.create_calls;
    g_runtime.last_enabled_extensions.clear();
    for (std::uint32_t i = 0; i < create_info->enabledExtensionCount; ++i) {
        if (create_info->enabledExtensionNames && create_info->enabledExtensionNames[i]) {
            g_runtime.last_enabled_extensions.emplace_back(create_info->enabledExtensionNames[i]);
        }
    }
    *instance = reinterpret_cast<XrInstance>(g_runtime.next_instance_id++);
    return XR_SUCCESS;
}

// Simulates a broken third-party layer that rejects XR_NULL_HANDLE in
// xrGetInstanceProcAddr (like pre-v1231 XR_APILAYER_OFXR_foveated).
PFN_xrGetInstanceProcAddr g_broken_next_get_proc = nullptr;

XRAPI_ATTR XrResult XRAPI_CALL broken_get_instance_proc_addr(
    XrInstance instance,
    const char* name,
    PFN_xrVoidFunction* function) {
    if (!name || !function) return XR_ERROR_VALIDATION_FAILURE;
    if (instance == XR_NULL_HANDLE) return XR_ERROR_HANDLE_INVALID;
    return g_broken_next_get_proc ? g_broken_next_get_proc(instance, name, function)
                                  : XR_ERROR_HANDLE_INVALID;
}

XRAPI_ATTR XrResult XRAPI_CALL broken_create_api_layer_instance(
    const XrInstanceCreateInfo* create_info,
    const XrApiLayerCreateInfo* layer_info,
    XrInstance* instance) {
    if (!create_info || !layer_info || !layer_info->nextInfo || !instance) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }
    g_broken_next_get_proc = layer_info->nextInfo->nextGetInstanceProcAddr;
    XrApiLayerCreateInfo next_info = *layer_info;
    next_info.nextInfo = layer_info->nextInfo->next;
    return layer_info->nextInfo->nextCreateApiLayerInstance(create_info, &next_info, instance);
}

// Simulates an intermediate layer that resolves XR_NULL_HANDLE lookups via
// openxr_loader.dll, returning a trampoline that fails when re-entered inside
// xrCreateInstance (e.g. Star Citizen with Khronos openxr_loader 1.1.60).
PFN_xrGetInstanceProcAddr g_reentrant_next_get_proc = nullptr;
std::uint32_t g_reentrant_enum_calls = 0;

XRAPI_ATTR XrResult XRAPI_CALL reentrant_enumerate_extensions(
    const char* /*layer_name*/,
    std::uint32_t /*property_capacity_input*/,
    std::uint32_t* /*property_count_output*/,
    XrExtensionProperties* /*properties*/) {
    ++g_reentrant_enum_calls;
    return XR_ERROR_RUNTIME_FAILURE;
}

XRAPI_ATTR XrResult XRAPI_CALL reentrant_get_instance_proc_addr(
    XrInstance instance,
    const char* name,
    PFN_xrVoidFunction* function) {
    if (!name || !function) return XR_ERROR_VALIDATION_FAILURE;
    *function = nullptr;
    if (instance == XR_NULL_HANDLE &&
        std::strcmp(name, "xrEnumerateInstanceExtensionProperties") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(&reentrant_enumerate_extensions);
        return XR_SUCCESS;
    }
    return g_reentrant_next_get_proc ? g_reentrant_next_get_proc(instance, name, function)
                                     : XR_ERROR_HANDLE_INVALID;
}

XRAPI_ATTR XrResult XRAPI_CALL reentrant_create_api_layer_instance(
    const XrInstanceCreateInfo* create_info,
    const XrApiLayerCreateInfo* layer_info,
    XrInstance* instance) {
    if (!create_info || !layer_info || !layer_info->nextInfo || !instance) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }
    g_reentrant_next_get_proc = layer_info->nextInfo->nextGetInstanceProcAddr;
    XrApiLayerCreateInfo next_info = *layer_info;
    next_info.nextInfo = layer_info->nextInfo->next;
    return layer_info->nextInfo->nextCreateApiLayerInstance(create_info, &next_info, instance);
}

// Simulates a runtime whose XR_NULL_HANDLE enumerator fails, paired with an
// intermediate layer that provides a working enumerator (tests probe fallback).
PFN_xrGetInstanceProcAddr g_working_next_get_proc = nullptr;

XRAPI_ATTR XrResult XRAPI_CALL failing_runtime_get_instance_proc_addr(
    XrInstance instance,
    const char* name,
    PFN_xrVoidFunction* function) {
    if (instance == XR_NULL_HANDLE && name && function &&
        std::strcmp(name, "xrEnumerateInstanceExtensionProperties") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(&reentrant_enumerate_extensions);
        return XR_SUCCESS;
    }
    return fake_get_instance_proc_addr(instance, name, function);
}

XRAPI_ATTR XrResult XRAPI_CALL working_get_instance_proc_addr(
    XrInstance instance,
    const char* name,
    PFN_xrVoidFunction* function) {
    if (!name || !function) return XR_ERROR_VALIDATION_FAILURE;
    *function = nullptr;
    if (instance == XR_NULL_HANDLE &&
        std::strcmp(name, "xrEnumerateInstanceExtensionProperties") == 0) {
        *function = reinterpret_cast<PFN_xrVoidFunction>(&fake_enumerate_extensions);
        return XR_SUCCESS;
    }
    return g_working_next_get_proc ? g_working_next_get_proc(instance, name, function)
                                   : XR_ERROR_HANDLE_INVALID;
}

XRAPI_ATTR XrResult XRAPI_CALL working_create_api_layer_instance(
    const XrInstanceCreateInfo* create_info,
    const XrApiLayerCreateInfo* layer_info,
    XrInstance* instance) {
    if (!create_info || !layer_info || !layer_info->nextInfo || !instance) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }
    g_working_next_get_proc = layer_info->nextInfo->nextGetInstanceProcAddr;
    XrApiLayerCreateInfo next_info = *layer_info;
    next_info.nextInfo = layer_info->nextInfo->next;
    return layer_info->nextInfo->nextCreateApiLayerInstance(create_info, &next_info, instance);
}

bool negotiate_layer(
    const char* dll_path,
    const char* layer_name,
    HMODULE& module_out,
    XrNegotiateApiLayerRequest& request_out) {
    module_out = LoadLibraryA(dll_path);
    if (!module_out) {
        std::cerr << "LoadLibrary failed for " << dll_path << ": " << GetLastError() << '\n';
        return false;
    }
    const auto negotiate = reinterpret_cast<PFN_xrNegotiateLoaderApiLayerInterface>(
        GetProcAddress(module_out, "xrNegotiateLoaderApiLayerInterface"));
    if (!negotiate) {
        std::cerr << "Missing xrNegotiateLoaderApiLayerInterface in " << dll_path << '\n';
        return false;
    }
    XrNegotiateLoaderInfo loader_info{};
    loader_info.structType = XR_LOADER_INTERFACE_STRUCT_LOADER_INFO;
    loader_info.structVersion = XR_LOADER_INFO_STRUCT_VERSION;
    loader_info.structSize = sizeof(loader_info);
    loader_info.minInterfaceVersion = 1;
    loader_info.maxInterfaceVersion = XR_CURRENT_LOADER_API_LAYER_VERSION;
    loader_info.minApiVersion = XR_MAKE_VERSION(1, 0, 0);
    loader_info.maxApiVersion = XR_CURRENT_API_VERSION;

    request_out = {};
    request_out.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST;
    request_out.structVersion = XR_API_LAYER_INFO_STRUCT_VERSION;
    request_out.structSize = sizeof(request_out);

    const XrResult res = negotiate(&loader_info, layer_name, &request_out);
    if (XR_FAILED(res) || !request_out.getInstanceProcAddr || !request_out.createApiLayerInstance) {
        std::cerr << "Negotiation failed for " << layer_name << ": " << res << '\n';
        return false;
    }
    return true;
}

bool has_extension(const std::vector<std::string>& list, const char* name) {
    return std::find(list.begin(), list.end(), name) != list.end();
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        std::cerr << "usage: xrfg_foveated_layer_chain_tests <bridge-layer-dll> <foveated-layer-dll>\n";
        return EXIT_FAILURE;
    }

    HMODULE bridge_mod = nullptr;
    HMODULE fov_mod = nullptr;
    XrNegotiateApiLayerRequest bridge_req{};
    XrNegotiateApiLayerRequest fov_req{};
    if (!negotiate_layer(argv[1], kBridgeLayerName, bridge_mod, bridge_req) ||
        !negotiate_layer(argv[2], kFoveatedLayerName, fov_mod, fov_req)) {
        return EXIT_FAILURE;
    }

    // 1. Direct XR_NULL_HANDLE proc checks on XR_APILAYER_OFXR_foveated.
    {
        PFN_xrVoidFunction fn = nullptr;
        const XrResult self_res =
            fov_req.getInstanceProcAddr(XR_NULL_HANDLE, "xrGetInstanceProcAddr", &fn);
        if (self_res != XR_SUCCESS || fn == nullptr) {
            std::cerr << "fov_get_instance_proc_addr(XR_NULL_HANDLE, xrGetInstanceProcAddr) failed: "
                      << self_res << '\n';
            return EXIT_FAILURE;
        }
        fn = nullptr;
        const XrResult enum_res = fov_req.getInstanceProcAddr(
            XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", &fn);
        if (enum_res == XR_ERROR_HANDLE_INVALID) {
            std::cerr << "fov_get_instance_proc_addr(XR_NULL_HANDLE, xrEnumerateInstanceExtensionProperties) "
                         "returned XR_ERROR_HANDLE_INVALID\n";
            return EXIT_FAILURE;
        }
    }

    // 2. Chained OFXR-Bridge -> XR_APILAYER_OFXR_foveated -> Fake Runtime
    //    (simulates statically-linked openxr_loader such as UEVR).
    {
        g_runtime = {};
        XrApiLayerNextInfo fov_next{};
        fov_next.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO;
        fov_next.structVersion = XR_API_LAYER_NEXT_INFO_STRUCT_VERSION;
        fov_next.structSize = sizeof(fov_next);
        strncpy_s(fov_next.layerName, kFoveatedLayerName, _TRUNCATE);
        fov_next.nextGetInstanceProcAddr = &fake_get_instance_proc_addr;
        fov_next.nextCreateApiLayerInstance = &fake_create_api_layer_instance;
        fov_next.next = nullptr;

        XrApiLayerNextInfo bridge_next{};
        bridge_next.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO;
        bridge_next.structVersion = XR_API_LAYER_NEXT_INFO_STRUCT_VERSION;
        bridge_next.structSize = sizeof(bridge_next);
        strncpy_s(bridge_next.layerName, kBridgeLayerName, _TRUNCATE);
        bridge_next.nextGetInstanceProcAddr = fov_req.getInstanceProcAddr;
        bridge_next.nextCreateApiLayerInstance = fov_req.createApiLayerInstance;
        bridge_next.next = &fov_next;

        XrApiLayerCreateInfo layer_create_info{};
        layer_create_info.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO;
        layer_create_info.structVersion = XR_API_LAYER_CREATE_INFO_STRUCT_VERSION;
        layer_create_info.structSize = sizeof(layer_create_info);
        layer_create_info.nextInfo = &bridge_next;

        const char* app_exts[] = {XR_KHR_D3D11_ENABLE_EXTENSION_NAME};
        XrInstanceCreateInfo create_info{XR_TYPE_INSTANCE_CREATE_INFO};
        strncpy_s(create_info.applicationInfo.applicationName, "UEVR-DX11-Test", _TRUNCATE);
        create_info.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
        create_info.enabledExtensionCount = 1;
        create_info.enabledExtensionNames = app_exts;

        XrInstance instance = XR_NULL_HANDLE;
        const XrResult res =
            bridge_req.createApiLayerInstance(&create_info, &layer_create_info, &instance);
        if (XR_FAILED(res) || instance == XR_NULL_HANDLE) {
            std::cerr << "Chained bridge->foveated createApiLayerInstance failed: " << res << '\n';
            return EXIT_FAILURE;
        }

        const bool has_d3d11 = has_extension(
            g_runtime.last_enabled_extensions, XR_KHR_D3D11_ENABLE_EXTENSION_NAME);
        const bool has_d3d12 = has_extension(
            g_runtime.last_enabled_extensions, XR_KHR_D3D12_ENABLE_EXTENSION_NAME);
        const bool has_clock = has_extension(
            g_runtime.last_enabled_extensions,
            XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME);
        const bool has_eye_gaze = has_extension(
            g_runtime.last_enabled_extensions, XR_EXT_EYE_GAZE_INTERACTION_EXTENSION_NAME);

        PFN_xrDestroyInstance destroy_fn = nullptr;
        bridge_req.getInstanceProcAddr(
            instance, "xrDestroyInstance", reinterpret_cast<PFN_xrVoidFunction*>(&destroy_fn));
        if (destroy_fn) destroy_fn(instance);

        if (!has_d3d11 || !has_d3d12 || !has_clock || !has_eye_gaze) {
            std::cerr << "Bridge->foveated chain missing negotiated extensions:"
                      << " d3d11=" << has_d3d11 << " d3d12=" << has_d3d12
                      << " clock=" << has_clock << " eye_gaze=" << has_eye_gaze << '\n';
            return EXIT_FAILURE;
        }
    }

    // 3. Chained OFXR-Bridge -> broken third-party layer (XR_ERROR_HANDLE_INVALID) -> Fake Runtime.
    {
        g_runtime = {};
        XrApiLayerNextInfo broken_next{};
        broken_next.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO;
        broken_next.structVersion = XR_API_LAYER_NEXT_INFO_STRUCT_VERSION;
        broken_next.structSize = sizeof(broken_next);
        strncpy_s(broken_next.layerName, kBrokenLayerName, _TRUNCATE);
        broken_next.nextGetInstanceProcAddr = &fake_get_instance_proc_addr;
        broken_next.nextCreateApiLayerInstance = &fake_create_api_layer_instance;
        broken_next.next = nullptr;

        XrApiLayerNextInfo bridge_next{};
        bridge_next.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO;
        bridge_next.structVersion = XR_API_LAYER_NEXT_INFO_STRUCT_VERSION;
        bridge_next.structSize = sizeof(bridge_next);
        strncpy_s(bridge_next.layerName, kBridgeLayerName, _TRUNCATE);
        bridge_next.nextGetInstanceProcAddr = &broken_get_instance_proc_addr;
        bridge_next.nextCreateApiLayerInstance = &broken_create_api_layer_instance;
        bridge_next.next = &broken_next;

        XrApiLayerCreateInfo layer_create_info{};
        layer_create_info.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO;
        layer_create_info.structVersion = XR_API_LAYER_CREATE_INFO_STRUCT_VERSION;
        layer_create_info.structSize = sizeof(layer_create_info);
        layer_create_info.nextInfo = &bridge_next;

        const char* app_exts[] = {XR_KHR_D3D11_ENABLE_EXTENSION_NAME};
        XrInstanceCreateInfo create_info{XR_TYPE_INSTANCE_CREATE_INFO};
        strncpy_s(create_info.applicationInfo.applicationName, "UEVR-DX11-BrokenNext", _TRUNCATE);
        create_info.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
        create_info.enabledExtensionCount = 1;
        create_info.enabledExtensionNames = app_exts;

        XrInstance instance = XR_NULL_HANDLE;
        const XrResult res =
            bridge_req.createApiLayerInstance(&create_info, &layer_create_info, &instance);
        if (XR_FAILED(res) || instance == XR_NULL_HANDLE) {
            std::cerr << "Chained bridge->broken createApiLayerInstance failed: " << res << '\n';
            return EXIT_FAILURE;
        }

        const bool has_d3d12 = has_extension(
            g_runtime.last_enabled_extensions, XR_KHR_D3D12_ENABLE_EXTENSION_NAME);
        const bool has_clock = has_extension(
            g_runtime.last_enabled_extensions,
            XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME);

        PFN_xrDestroyInstance destroy_fn = nullptr;
        bridge_req.getInstanceProcAddr(
            instance, "xrDestroyInstance", reinterpret_cast<PFN_xrVoidFunction*>(&destroy_fn));
        if (destroy_fn) destroy_fn(instance);

        if (!has_d3d12 || !has_clock) {
            std::cerr << "Bridge->broken chain failed to walk nextInfo:"
                      << " d3d12=" << has_d3d12 << " clock=" << has_clock << '\n';
            return EXIT_FAILURE;
        }
    }

    // 4. Chained OFXR-Bridge -> re-entrant loader trampoline layer -> Fake Runtime
    //    (simulates Star Citizen Vulkan with openxr_loader.dll + OFXR_foveated).
    //    Bottom-up nextInfo walk must hit the runtime directly without calling
    //    the intermediate layer's failing re-entrant trampoline.
    {
        g_runtime = {};
        g_reentrant_enum_calls = 0;
        XrApiLayerNextInfo reentrant_next{};
        reentrant_next.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO;
        reentrant_next.structVersion = XR_API_LAYER_NEXT_INFO_STRUCT_VERSION;
        reentrant_next.structSize = sizeof(reentrant_next);
        strncpy_s(reentrant_next.layerName, kReentrantLayerName, _TRUNCATE);
        reentrant_next.nextGetInstanceProcAddr = &fake_get_instance_proc_addr;
        reentrant_next.nextCreateApiLayerInstance = &fake_create_api_layer_instance;
        reentrant_next.next = nullptr;

        XrApiLayerNextInfo bridge_next{};
        bridge_next.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO;
        bridge_next.structVersion = XR_API_LAYER_NEXT_INFO_STRUCT_VERSION;
        bridge_next.structSize = sizeof(bridge_next);
        strncpy_s(bridge_next.layerName, kBridgeLayerName, _TRUNCATE);
        bridge_next.nextGetInstanceProcAddr = &reentrant_get_instance_proc_addr;
        bridge_next.nextCreateApiLayerInstance = &reentrant_create_api_layer_instance;
        bridge_next.next = &reentrant_next;

        XrApiLayerCreateInfo layer_create_info{};
        layer_create_info.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO;
        layer_create_info.structVersion = XR_API_LAYER_CREATE_INFO_STRUCT_VERSION;
        layer_create_info.structSize = sizeof(layer_create_info);
        layer_create_info.nextInfo = &bridge_next;

        const char* app_exts[] = {kVulkanEnable2ExtensionName};
        XrInstanceCreateInfo create_info{XR_TYPE_INSTANCE_CREATE_INFO};
        strncpy_s(create_info.applicationInfo.applicationName, "StarCitizen-Vulkan-Test", _TRUNCATE);
        create_info.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
        create_info.enabledExtensionCount = 1;
        create_info.enabledExtensionNames = app_exts;

        XrInstance instance = XR_NULL_HANDLE;
        const XrResult res =
            bridge_req.createApiLayerInstance(&create_info, &layer_create_info, &instance);
        if (XR_FAILED(res) || instance == XR_NULL_HANDLE) {
            std::cerr << "Chained bridge->reentrant createApiLayerInstance failed: " << res << '\n';
            return EXIT_FAILURE;
        }

        const bool has_vk2 = has_extension(
            g_runtime.last_enabled_extensions, kVulkanEnable2ExtensionName);
        const bool has_d3d12 = has_extension(
            g_runtime.last_enabled_extensions, XR_KHR_D3D12_ENABLE_EXTENSION_NAME);
        const bool has_clock = has_extension(
            g_runtime.last_enabled_extensions,
            XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME);

        PFN_xrDestroyInstance destroy_fn = nullptr;
        bridge_req.getInstanceProcAddr(
            instance, "xrDestroyInstance", reinterpret_cast<PFN_xrVoidFunction*>(&destroy_fn));
        if (destroy_fn) destroy_fn(instance);

        if (!has_vk2 || !has_d3d12 || !has_clock || g_reentrant_enum_calls != 0) {
            std::cerr << "Bridge->reentrant Vulkan chain failed:"
                      << " vk2=" << has_vk2 << " d3d12=" << has_d3d12
                      << " clock=" << has_clock
                      << " reentrant_calls=" << g_reentrant_enum_calls << '\n';
            return EXIT_FAILURE;
        }
    }

    // 5. Probe fallback: if the bottom node returns a failing enumerator,
    //    resolve_enumerate_instance_extensions must reject it and continue
    //    walking upward to a working enumerator.
    {
        g_runtime = {};
        g_reentrant_enum_calls = 0;
        XrApiLayerNextInfo working_next{};
        working_next.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO;
        working_next.structVersion = XR_API_LAYER_NEXT_INFO_STRUCT_VERSION;
        working_next.structSize = sizeof(working_next);
        strncpy_s(working_next.layerName, kWorkingLayerName, _TRUNCATE);
        working_next.nextGetInstanceProcAddr = &failing_runtime_get_instance_proc_addr;
        working_next.nextCreateApiLayerInstance = &fake_create_api_layer_instance;
        working_next.next = nullptr;

        XrApiLayerNextInfo bridge_next{};
        bridge_next.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO;
        bridge_next.structVersion = XR_API_LAYER_NEXT_INFO_STRUCT_VERSION;
        bridge_next.structSize = sizeof(bridge_next);
        strncpy_s(bridge_next.layerName, kBridgeLayerName, _TRUNCATE);
        bridge_next.nextGetInstanceProcAddr = &working_get_instance_proc_addr;
        bridge_next.nextCreateApiLayerInstance = &working_create_api_layer_instance;
        bridge_next.next = &working_next;

        XrApiLayerCreateInfo layer_create_info{};
        layer_create_info.structType = XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO;
        layer_create_info.structVersion = XR_API_LAYER_CREATE_INFO_STRUCT_VERSION;
        layer_create_info.structSize = sizeof(layer_create_info);
        layer_create_info.nextInfo = &bridge_next;

        const char* app_exts[] = {kVulkanEnable2ExtensionName};
        XrInstanceCreateInfo create_info{XR_TYPE_INSTANCE_CREATE_INFO};
        strncpy_s(create_info.applicationInfo.applicationName, "ProbeFallback-Test", _TRUNCATE);
        create_info.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
        create_info.enabledExtensionCount = 1;
        create_info.enabledExtensionNames = app_exts;

        XrInstance instance = XR_NULL_HANDLE;
        const XrResult res =
            bridge_req.createApiLayerInstance(&create_info, &layer_create_info, &instance);
        if (XR_FAILED(res) || instance == XR_NULL_HANDLE) {
            std::cerr << "Chained bridge->working->failingRuntime createApiLayerInstance failed: "
                      << res << '\n';
            return EXIT_FAILURE;
        }

        const bool has_d3d12 = has_extension(
            g_runtime.last_enabled_extensions, XR_KHR_D3D12_ENABLE_EXTENSION_NAME);
        const bool has_clock = has_extension(
            g_runtime.last_enabled_extensions,
            XR_KHR_WIN32_CONVERT_PERFORMANCE_COUNTER_TIME_EXTENSION_NAME);

        PFN_xrDestroyInstance destroy_fn = nullptr;
        bridge_req.getInstanceProcAddr(
            instance, "xrDestroyInstance", reinterpret_cast<PFN_xrVoidFunction*>(&destroy_fn));
        if (destroy_fn) destroy_fn(instance);

        if (!has_d3d12 || !has_clock || g_reentrant_enum_calls == 0) {
            std::cerr << "Probe fallback test failed:"
                      << " d3d12=" << has_d3d12 << " clock=" << has_clock
                      << " probed_failing_calls=" << g_reentrant_enum_calls << '\n';
            return EXIT_FAILURE;
        }
    }

    FreeLibrary(fov_mod);
    FreeLibrary(bridge_mod);
    std::cout << "Foveated layer chain negotiation tests passed\n";
    return EXIT_SUCCESS;
}
