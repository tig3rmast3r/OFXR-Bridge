// Exercise the production handlers without launching a real tray, installing
// a layer, or touching Khronos registry keys. Every mutation is confined to a
// uniquely named test directory and Software/OFXRBridgeTest subkey.
#include "../src/tray/main.cpp"

#include <iostream>
#include <thread>
#include <functional>
#include <exception>
#include "xrfg/diagnostic_hotkeys.hpp"

namespace {
void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

struct Fixture {
    AppState state;
    Fixture() {
        const auto id = std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());
        state.local_directory = std::filesystem::temp_directory_path() / (L"ofxr-lifecycle-" + id);
        state.registry_subkey = L"Software\\OFXRBridgeTest\\lifecycle-" + id;
        std::filesystem::create_directories(state.local_directory);
    }
    ~Fixture() {
        RegDeleteTreeW(HKEY_CURRENT_USER, state.registry_subkey.c_str());
        // This is only the exact directory created by this fixture.
        std::error_code ignored;
        if (state.local_directory.is_absolute() &&
            state.local_directory.filename().wstring().starts_with(L"ofxr-lifecycle-"))
            std::filesystem::remove_all(state.local_directory, ignored);
    }
    std::filesystem::path seed(std::wstring_view version, unsigned id, bool json = true) {
        const auto path = state.local_directory / L"RuntimeLayer" / version /
            (L"XR_APILAYER_OFXRBridge_manual-42-" + std::to_wstring(id) + L".json");
        std::filesystem::create_directories(path.parent_path());
        if (json) std::ofstream(path) << "{}";
        require(xrfg::implicit_layer::register_manifest(
            path, xrfg::implicit_layer::RegistryScope::current_user,
            nullptr, state.registry_subkey), "seed registration");
        return path;
    }
    bool registered(const std::filesystem::path& path) {
        return xrfg::implicit_layer::manifest_registered(
            path, xrfg::implicit_layer::RegistryScope::current_user,
            state.registry_subkey);
    }
};

void cross_version_cleanup() {
    Fixture test;
    const auto original_profile = test.state.local_directory.parent_path() / L"OFXR Bridge";
    const auto original_manifest = original_profile / L"RuntimeLayer" / L"v444" /
        L"XR_APILAYER_OFXRBridge_manual-1-1.json";
    require(!xrfg::implicit_layer::owned_registration_path(original_manifest, test.state.local_directory),
        "same-prefix manifests in the original tray profile are never owned by this candidate");
    const auto old = test.seed(L"v065", 1);
    const auto current = test.seed(L"v069", 2);
    const auto missing = test.seed(L"v068", 3, false);
    const auto legacy = test.seed(L"", 4);
    const auto foreign = current.parent_path() / L"XR_APILAYER_another_vendor.json";
    const auto outside = test.state.local_directory / L"Outside" / old.filename();
    std::filesystem::create_directories(outside.parent_path());
    std::ofstream(foreign) << "foreign";
    std::ofstream(outside) << "outside";
    require(xrfg::implicit_layer::register_manifest(
        foreign, xrfg::implicit_layer::RegistryScope::current_user,
        nullptr, test.state.registry_subkey), "foreign registration");
    require(xrfg::implicit_layer::register_manifest(
        outside, xrfg::implicit_layer::RegistryScope::current_user,
        nullptr, test.state.registry_subkey), "outside registration");
    const auto orphan = current.parent_path() / L"XR_APILAYER_OFXRBridge_manual-99-99.json";
    std::ofstream(orphan) << "orphan";
    const auto dll = old.parent_path() / L"XR_APILAYER_XRFrameBridge_diagnostic.dll";
    const auto ini = old.parent_path() / L"ofxr_bridge.ini";
    const auto log = old.parent_path() / L"flight.log";
    std::ofstream(dll) << "untouched DLL fixture";
    std::ofstream(ini) << "untouched settings";
    std::ofstream(log) << "untouched log";
    std::wstring error;
    // Reopened/disarmed tray: no in-memory manifest and armed=false.
    require(!test.state.armed && test.state.armed_manifest.empty(), "fresh tray state");
    require(disarm_bridge(test.state, &error), "fresh tray disarm all versions");
    for (const auto& path : {old, current, missing, legacy, orphan}) {
        require(!test.registered(path), "owned registration removed");
        require(!std::filesystem::exists(path), "owned JSON removed");
    }
    require(test.registered(foreign) && test.registered(outside), "foreign registrations untouched");
    for (const auto& path : {foreign, outside, dll, ini, log})
        require(std::filesystem::exists(path), "unrelated files untouched");
    require(disarm_bridge(test.state, &error), "repeated cleanup is idempotent");
    require(std::filesystem::exists(test.state.local_directory / L"tray-lifecycle.log"), "lifecycle log independent of recorder");
    const auto rearmed = test.seed(L"v069", 5);
    require(test.registered(rearmed) && !test.registered(old), "upgrade leaves only the new registration");
    // An old watchdog is scoped to its old lease: it cannot disarm a new arm.
    require(xrfg::implicit_layer::retire_manifest(
        old, xrfg::implicit_layer::RegistryScope::current_user,
        &error, test.state.registry_subkey), "late old watchdog");
    require(test.registered(rearmed), "late watchdog preserves new arm");
}

void ownership() {
    const std::filesystem::path root = L"C:\\Users\\Test\\OFXR Bridge";
    const auto valid = root / L"RuntimeLayer\\v065\\XR_APILAYER_OFXRBridge_manual-32292-11205031.json";
    require(xrfg::implicit_layer::owned_registration_path(valid, root), "reported v065 value accepted");
    require(xrfg::implicit_layer::owned_registration_path(root / L"RuntimeLayer/R1000/XR_APILAYER_OFXRBridge_manual-1-2.json",root), "Radeon lane owned manifest");
    require(!xrfg::implicit_layer::owned_registration_path(root / L"RuntimeLayer/R1000-extra/XR_APILAYER_OFXRBridge_manual-1-2.json",root), "malformed Radeon lane refused");
    for (const auto& bad : {
        root / L"RuntimeLayer\\v065\\XR_APILAYER_OFXRBridge_manual-abc.json",
        root / L"RuntimeLayer\\v065\\XR_APILAYER_OFXRBridge_manual-1-2-3.json",
        root / L"RuntimeLayer\\v065\\XR_APILAYER_OFXRBridge_manual--2.json",
        root / L"RuntimeLayer\\v065\\nested\\XR_APILAYER_OFXRBridge_manual-1-2.json",
        root / L"RuntimeLayer\\v065\\..\\v068\\XR_APILAYER_OFXRBridge_manual-1-2.json",
        root / L"RuntimeLayer\\other\\XR_APILAYER_OFXRBridge_manual-1-2.json",
        std::filesystem::path(L"relative\\RuntimeLayer\\v065\\XR_APILAYER_OFXRBridge_manual-1-2.json")})
        require(!xrfg::implicit_layer::owned_registration_path(bad, root), "unsafe/unrelated path rejected");
}

HWND make_window(AppState& state) {
    static bool registered = false;
    if (!registered) {
        WNDCLASSW window_class{};
        window_class.hInstance = GetModuleHandleW(nullptr);
        window_class.lpfnWndProc = window_procedure;
        window_class.lpszClassName = L"OFXRBridgeLifecycleTest";
        require(RegisterClassW(&window_class) != 0, "register hidden test window");
        registered = true;
    }
    const auto window = CreateWindowW(L"OFXRBridgeLifecycleTest", L"OFXR lifecycle test",
        WS_OVERLAPPED, 0, 0, 1, 1, nullptr, nullptr, GetModuleHandleW(nullptr), &state);
    require(window != nullptr, "create hidden test window");
    return window;
}

void window_lifecycle() {
    for (const bool menu_quit : {false, true}) {
        Fixture test;
        const auto old = test.seed(L"v065", menu_quit ? 10 : 11);
        const HWND window = make_window(test.state);
        if (menu_quit) handle_command(test.state, exit_application);
        else SendMessageW(window, WM_CLOSE, 0, 0);
        require(!IsWindow(window), "Quit/close destroys window only after cleanup");
        require(!test.registered(old) && !std::filesystem::exists(old), "Quit/close cleans old versions when unarmed");
    }
    Fixture test;
    const auto old = test.seed(L"v065", 20);
    const HWND window = make_window(test.state);
    require(SendMessageW(window, WM_QUERYENDSESSION, 0, ENDSESSION_LOGOFF) == TRUE, "shutdown query accepted after cleanup");
    require(!test.registered(old) && !std::filesystem::exists(old), "cleanup completes before shutdown query returns");
    SendMessageW(window, WM_ENDSESSION, FALSE, 0);
    require(IsWindow(window) && !test.state.armed, "cancelled shutdown stays disarmed");
    const auto newer = test.seed(L"v069", 21);
    SendMessageW(window, WM_ENDSESSION, TRUE, ENDSESSION_LOGOFF);
    require(!IsWindow(window) && !test.registered(newer), "actual logoff repeats cleanup");
}

void blocked_manifest() {
    Fixture test;
    const auto blocked = test.seed(L"v065", 30);
    const auto other = test.seed(L"v068", 31);
    const HANDLE file = CreateFileW(blocked.c_str(), GENERIC_READ, FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    require(file != INVALID_HANDLE_VALUE, "lock JSON fixture");
    const HWND window = make_window(test.state);
    const auto result = SendMessageW(window, WM_QUERYENDSESSION, 0, 0);
    CloseHandle(file);
    require(result == FALSE, "failed cleanup does not report shutdown ready");
    require(!test.registered(blocked) && !test.registered(other), "disable registrations even when JSON is locked");
    require(!std::filesystem::exists(other), "one failure does not skip other versions");
    require(std::filesystem::exists(blocked), "locked JSON preserved for retry");
    require(SendMessageW(window, WM_QUERYENDSESSION, 0, 0) == TRUE, "cleanup retry succeeds");
    SendMessageW(window, WM_ENDSESSION, TRUE, 0);
    require(!std::filesystem::exists(blocked), "retry removes orphaned JSON");
}

void runtime_stop_and_watchdog() {
    Fixture test;
    const auto manifest = test.seed(L"v069", 40);
    HANDLE event = xrfg::implicit_layer::create_arm_signal(manifest);
    require(event != nullptr, "create arm event");
    require(write_runtime_configuration(test.state, nullptr, manifest), "write private control configuration");
    xrfg::implicit_layer::ManualArmControl reader(runtime_directory(test.state.local_directory));
    require(!reader.stop_requested(), "loaded DLL initially enabled");
    // Reopened tray has neither the old event handle nor the old manifest path.
    const HWND window = make_window(test.state);
    SendMessageW(window, WM_CLOSE, 0, 0);
    require(reader.stop_requested(), "Quit signals loaded DLL through registry discovery");
    require(!IsWindow(window) && !test.registered(manifest), "Quit removes registration before exit");
    CloseHandle(event);

    const auto next = test.seed(L"v069", 41);
    event = xrfg::implicit_layer::create_arm_signal(next);
    require(event != nullptr, "new arm has a distinct event");
    require(write_runtime_configuration(test.state, nullptr, next), "new arm control configuration");
    xrfg::implicit_layer::ManualArmControl next_reader(runtime_directory(test.state.local_directory));
    require(!next_reader.stop_requested() && reader.stop_requested(), "new arm never resurrects old session");
    const HANDLE parent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    bool cleaned = false;
    std::wstring error;
    std::thread watchdog([&] { cleaned = watch_registered_arm(parent, next,
        test.state.local_directory, &error,
        xrfg::implicit_layer::RegistryScope::current_user,
        test.state.registry_subkey); });
    SetEvent(parent); // A signalled process handle uses the identical wait path.
    watchdog.join();
    CloseHandle(parent);
    require(cleaned && next_reader.stop_requested() && !test.registered(next), "watchdog disables reader and unregisters after owner exit");
    CloseHandle(event);

    // Missing event is fail-closed for managed DLLs; embedded INIs have no lease.
    const auto absent = test.state.local_directory / L"RuntimeLayer\\v069\\XR_APILAYER_OFXRBridge_manual-8-8.json";
    require(write_runtime_configuration(test.state, nullptr, absent), "write absent lease");
    xrfg::implicit_layer::ManualArmControl absent_reader(runtime_directory(test.state.local_directory));
    require(absent_reader.stop_requested(), "orphaned managed DLL starts disabled");
    xrfg::implicit_layer::ManualArmControl embedded(test.state.local_directory / L"embedded");
    require(!embedded.stop_requested(), "embedded layer without tray control unchanged");
}

void integrity_scope_policy() {
    using xrfg::implicit_layer::RegistryScope;
    require(xrfg::implicit_layer::registry_scope_for_integrity_rid(
                SECURITY_MANDATORY_MEDIUM_RID) == RegistryScope::current_user,
        "medium integrity must use HKCU");
    require(xrfg::implicit_layer::registry_scope_for_integrity_rid(
                SECURITY_MANDATORY_HIGH_RID) == RegistryScope::local_machine,
        "high integrity must use HKLM");
    require(xrfg::implicit_layer::registry_scope_for_integrity_rid(
                SECURITY_MANDATORY_SYSTEM_RID) == RegistryScope::local_machine,
        "system integrity must use HKLM");
    const auto current = xrfg::implicit_layer::preferred_registry_scope();
    require(current == RegistryScope::current_user ||
            current == RegistryScope::local_machine,
        "current process scope must be valid");
}

void experimental_preferences() {
    Fixture test;test.state.settings_path=test.state.local_directory/L"ofxr-bridge.ini";
    std::wstring error;const auto revision=xrfg::autonomous::snapshot().revision;
    using xrfg::standalone::RuntimePacing;
    for(const auto mode:{RuntimePacing::automatic,RuntimePacing::force_vdxr,RuntimePacing::force_steamvr}) {
        require(set_pacing_preference(test.state,mode,&error),"global pacing choice saved");
        AppState restarted;restarted.settings_path=test.state.settings_path;load_settings(restarted);
        require(restarted.settings.pacing==mode,"global pacing survives tray restart");
    }
    require(xrfg::autonomous::snapshot().revision==revision,"tray choices do not reconfigure live game");
    require(xrfg::standalone::serialize_settings(test.state.settings).find("afw_only=")==std::string::npos,"AFW Only is not a tray preference");
    test.state.settings_path=test.state.local_directory;
    require(!set_pacing_preference(test.state,RuntimePacing::automatic,&error),"pacing save failure reported");
}

void queue_preference() {
    Fixture test;
    test.state.settings_path = test.state.local_directory / L"tray.ini";
    const auto revision = xrfg::autonomous::snapshot().revision;
    std::wstring error;
    require(set_steamvr_queue_preference(test.state, false, &error), "unarmed queue selection saved");
    AppState restarted;
    restarted.settings_path = test.state.settings_path;
    load_settings(restarted);
    require(!restarted.settings.steamvr_separate_queue, "shared queue survives tray restart");
    const auto runtime = runtime_directory(test.state.local_directory);
    std::filesystem::create_directories(runtime);
    const auto ini = runtime / L"ofxr_bridge.ini";
    std::ofstream(ini) << "[ofxr]\nenabled=0\nseparate_synthesis=1\nsingle_swapchain_rings=0\n[experimental]\nkeep_me=42\n";
    test.state.armed = true; // No registration: exercise the production preference transaction only.
    require(set_steamvr_queue_preference(test.state, true, &error), "armed separate choice saved");
    require(GetPrivateProfileIntW(L"ofxr", L"steamvr_separate_queue", -1, ini.c_str()) == 1, "new session reads separate");
    require(set_steamvr_queue_preference(test.state, false, &error), "armed shared choice saved");
    require(GetPrivateProfileIntW(L"ofxr", L"steamvr_separate_queue", -1, ini.c_str()) == 0, "new session reads shared");
    require(GetPrivateProfileIntW(L"ofxr", L"enabled", -1, ini.c_str()) == 0 &&
        GetPrivateProfileIntW(L"ofxr", L"separate_synthesis", -1, ini.c_str()) == 1 &&
        GetPrivateProfileIntW(L"experimental", L"keep_me", -1, ini.c_str()) == 42, "startup choice preserves live renderer values");
    require(xrfg::autonomous::snapshot().revision == revision, "queue choice does not request a live renderer reconfiguration");
    test.state.armed = false;
    test.state.settings_path = test.state.local_directory; // A directory cannot be replaced by the settings file.
    require(!set_steamvr_queue_preference(test.state, true, &error) && !test.state.settings.steamvr_separate_queue,
        "failed persistence rolls back the selection");
}
void pacing_menu_policy() {
    AppState state;state.settings.pacing=xrfg::standalone::RuntimePacing::force_vdxr;
    auto menu=CreatePopupMenu();require(menu!=nullptr,"pacing menu fixture");
    append_legacy_pacing_menu(menu,state,false);
    require(GetMenuItemCount(menu)==0,"Basic tray hides Auto/VDXR/SteamVR entirely");
    append_legacy_pacing_menu(menu,state,true);auto pacing=GetSubMenu(menu,0);
    require(GetMenuItemCount(menu)==1 && pacing && GetMenuItemCount(pacing)==3,"Advanced tray retains all legacy runtime choices");
    require(GetMenuState(pacing,pacing_vdxr,MF_BYCOMMAND)&MF_CHECKED,"Advanced restores stored runtime selection");
    require(state.settings.pacing==xrfg::standalone::RuntimePacing::force_vdxr,"hiding menu preserves saved launcher preference");
    DestroyMenu(menu);
}
void persistent_openxr_registration_order() {
    Fixture test;
    test.state.settings_path = test.state.local_directory / L"ofxr-bridge.ini";
    const auto enumerate_order = [&]() {
        std::vector<std::wstring> names;
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, test.state.registry_subkey.c_str(), 0,
                KEY_QUERY_VALUE | KEY_WOW64_64KEY, &key) == ERROR_SUCCESS) {
            std::vector<wchar_t> name(32768);
            for (DWORD index = 0;; ++index) {
                DWORD count = static_cast<DWORD>(name.size());
                const auto status = RegEnumValueW(key, index, name.data(), &count,
                    nullptr, nullptr, nullptr, nullptr);
                if (status == ERROR_NO_MORE_ITEMS) break;
                require(status == ERROR_SUCCESS, "enumerate test registry order");
                names.emplace_back(name.data(), count);
            }
            RegCloseKey(key);
        }
        return names;
    };

    const auto persistent_main = xrfg::implicit_layer::persistent_manifest_path(test.state.local_directory);
    const auto persistent_fov = xrfg::implicit_layer::persistent_foveated_manifest_path(test.state.local_directory);
    const auto foreign_mirror = test.state.local_directory / L"Foreign\\XR_APILAYER_VectorXR.json";
    std::filesystem::create_directories(persistent_main.parent_path());
    std::filesystem::create_directories(foreign_mirror.parent_path());
    std::ofstream(persistent_main) << "{}";
    std::ofstream(persistent_fov) << "{}";
    std::ofstream(foreign_mirror) << "{}";

    require(xrfg::implicit_layer::foveated_manifest_for(persistent_main) == persistent_fov,
        "persistent foveated path derives cleanly");
    require(xrfg::implicit_layer::x86_manifest_for(persistent_main) ==
            xrfg::implicit_layer::persistent_x86_manifest_path(test.state.local_directory),
        "persistent x86 path derives cleanly");
    require(xrfg::implicit_layer::persistent_registration_path(persistent_main, test.state.local_directory),
        "persistent main registration recognized");
    require(xrfg::implicit_layer::persistent_registration_path(
            persistent_fov, test.state.local_directory, xrfg::implicit_layer::kFoveatedManifestPrefix),
        "persistent foveated registration recognized");

    // Register OFXR persistent layers ABOVE a downstream mirror layer, plus a
    // legacy ephemeral entry to verify migration cleans ephemeral entries.
    require(xrfg::implicit_layer::register_manifest(
        persistent_main, xrfg::implicit_layer::RegistryScope::current_user,
        nullptr, test.state.registry_subkey), "register persistent main");
    require(xrfg::implicit_layer::register_manifest(
        persistent_fov, xrfg::implicit_layer::RegistryScope::current_user,
        nullptr, test.state.registry_subkey), "register persistent foveated");
    require(xrfg::implicit_layer::register_manifest(
        foreign_mirror, xrfg::implicit_layer::RegistryScope::current_user,
        nullptr, test.state.registry_subkey), "register foreign mirror below OFXR");
    const auto legacy_ephemeral = test.seed(L"v1354", 77);

    std::wstring error;
    test.state.settings.keep_openxr_layer_registered = true;
    require(disarm_bridge(test.state, &error), "disarm with keep_openxr_layer_registered enabled");

    // Legacy ephemeral entry is removed; persistent entries stay disabled in-place.
    require(!test.registered(legacy_ephemeral) && !std::filesystem::exists(legacy_ephemeral),
        "ephemeral legacy entry deleted during persistent disarm");
    require(!test.registered(persistent_main) &&
            xrfg::implicit_layer::manifest_entry_present(
                persistent_main, xrfg::implicit_layer::RegistryScope::current_user, test.state.registry_subkey) &&
            std::filesystem::exists(persistent_main),
        "persistent main disabled in-place");
    require(!test.registered(persistent_fov) &&
            xrfg::implicit_layer::manifest_entry_present(
                persistent_fov, xrfg::implicit_layer::RegistryScope::current_user, test.state.registry_subkey) &&
            std::filesystem::exists(persistent_fov),
        "persistent foveated disabled in-place");

    const auto order_while_disabled = enumerate_order();
    require(order_while_disabled.size() == 3 &&
            std::filesystem::path(order_while_disabled[0]) == std::filesystem::absolute(persistent_main).lexically_normal() &&
            std::filesystem::path(order_while_disabled[1]) == std::filesystem::absolute(persistent_fov).lexically_normal() &&
            std::filesystem::path(order_while_disabled[2]) == std::filesystem::absolute(foreign_mirror).lexically_normal(),
        "disabled persistent entries keep exact registry order above foreign mirror");

    // Re-enabling updates DWORD 1 -> 0 in-place without dropping below foreign_mirror.
    require(xrfg::implicit_layer::register_manifest(
        persistent_main, xrfg::implicit_layer::RegistryScope::current_user,
        nullptr, test.state.registry_subkey), "re-enable persistent main");
    require(xrfg::implicit_layer::register_manifest(
        persistent_fov, xrfg::implicit_layer::RegistryScope::current_user,
        nullptr, test.state.registry_subkey), "re-enable persistent foveated");
    const auto order_after_reenable = enumerate_order();
    require(order_after_reenable == order_while_disabled,
        "re-enabling persistent entries preserves exact registry order");

    // Watchdog on unexpected parent exit disables persistent entries in-place
    // and signals the loaded layer without deleting registry slots or JSONs.
    const auto lease1 = runtime_directory(test.state.local_directory) / L"XR_APILAYER_OFXRBridge_manual-10-1.json";
    HANDLE event1 = xrfg::implicit_layer::create_arm_signal(lease1);
    require(event1 != nullptr, "create persistent arm event 1");
    require(write_runtime_configuration(test.state, nullptr, lease1), "write persistent control_event 1");
    xrfg::implicit_layer::ManualArmControl reader1(runtime_directory(test.state.local_directory));
    require(!reader1.stop_requested(), "persistent reader initially active");
    const HANDLE crash_parent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    bool cleaned = false;
    std::thread crash_watchdog([&] {
        cleaned = watch_registered_arm(crash_parent, persistent_main,
            test.state.local_directory, &error,
            xrfg::implicit_layer::RegistryScope::current_user,
            test.state.registry_subkey, {}, xrfg::implicit_layer::arm_signal_name(lease1));
    });
    SetEvent(crash_parent);
    crash_watchdog.join();
    CloseHandle(crash_parent);
    require(cleaned && reader1.stop_requested(), "persistent watchdog signals stop on parent exit");
    require(!test.registered(persistent_main) && !test.registered(persistent_fov) &&
            xrfg::implicit_layer::manifest_entry_present(
                persistent_main, xrfg::implicit_layer::RegistryScope::current_user, test.state.registry_subkey) &&
            enumerate_order() == order_while_disabled,
        "persistent watchdog disables in-place while preserving order");
    CloseHandle(event1);

    // Normal disarm / superseding arm: signaling arm event causes old watchdog
    // to exit without touching a newer persistent arm.
    require(xrfg::implicit_layer::register_manifest(
        persistent_main, xrfg::implicit_layer::RegistryScope::current_user,
        nullptr, test.state.registry_subkey), "re-arm persistent main for normal stop test");
    const auto lease2 = runtime_directory(test.state.local_directory) / L"XR_APILAYER_OFXRBridge_manual-10-2.json";
    HANDLE event2 = xrfg::implicit_layer::create_arm_signal(lease2);
    require(event2 != nullptr, "create persistent arm event 2");
    require(write_runtime_configuration(test.state, nullptr, lease2), "write persistent control_event 2");
    const HANDLE live_parent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    bool normal_exit = false;
    std::thread normal_watchdog([&] {
        normal_exit = watch_registered_arm(live_parent, persistent_main,
            test.state.local_directory, &error,
            xrfg::implicit_layer::RegistryScope::current_user,
            test.state.registry_subkey, {}, xrfg::implicit_layer::arm_signal_name(lease2));
    });
    SetEvent(event2);
    normal_watchdog.join();
    CloseHandle(live_parent);
    CloseHandle(event2);
    require(normal_exit && test.registered(persistent_main),
        "signaled arm event lets persistent watchdog exit without disabling newer arm");

    // Unchecking the option while disarmed removes persistent entries & JSONs.
    require(disarm_bridge(test.state, &error), "disarm before unchecking option");
    require(set_keep_openxr_layer_registered(test.state, false, &error),
        "unchecking keep_openxr_layer_registered cleans up persistent entries");
    require(!xrfg::implicit_layer::manifest_entry_present(
                persistent_main, xrfg::implicit_layer::RegistryScope::current_user, test.state.registry_subkey) &&
            !xrfg::implicit_layer::manifest_entry_present(
                persistent_fov, xrfg::implicit_layer::RegistryScope::current_user, test.state.registry_subkey) &&
            !std::filesystem::exists(persistent_main) &&
            !std::filesystem::exists(persistent_fov) &&
            test.registered(foreign_mirror),
        "unchecking option removes persistent OFXR entries and preserves foreign mirror");
}

#include "tray_keybind_tests.inc"
#include "tray_rife_setup_tests.inc"
} // namespace

int main(int argc,char** argv) {
    if(argc>1 && std::string_view(argv[1])=="keybind-child") {
        require(xrfg::autonomous::initialize_game_configuration(L"KeybindChild.exe"),"bind child game profile");
        const auto keys=xrfg::autonomous::keybinds();
        for(unsigned i=0;i<xrfg::kKeybindCount;++i)if(keys.bindings.keys[i]!=xrfg::KeybindChord{6,VK_F17+i})return 1;
        return 0;
    }
    Fixture isolated_control;
    SetEnvironmentVariableW(L"OFXR_BRIDGE_PROFILE_DIR",isolated_control.state.local_directory.c_str());
    try {
        if(argc>1 && std::string_view(argv[1])=="keybinds"){keybind_ui_tests(isolated_control.state);return 0;}
        if(argc>1 && std::string_view(argv[1])=="rife-setup"){rife_setup_ui_tests();return 0;}
        ownership();
        cross_version_cleanup();
        window_lifecycle();
        blocked_manifest();
        runtime_stop_and_watchdog();
        integrity_scope_policy();
        queue_preference();
        pacing_menu_policy();
        experimental_preferences();
        persistent_openxr_registration_order();
        std::cout << "V074 dual-hive registry recovery and production tray lifecycle checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
