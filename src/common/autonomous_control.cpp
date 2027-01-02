#include "xrfg/autonomous_control.hpp"
#include "xrfg/nr_hosted_models.hpp"
#include "xrfg/foveated_math.hpp"
#include "xrfg/gpu_route_support.hpp"
#include "xrfg/rife_resolution.hpp"
#include "xrfg/desktop_profiles.hpp"
#include "xrfg/benchmark_suite.hpp"
#include "xrfg/presented_output_rate.hpp"
#include "xrfg/osr_full_warp.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <limits>
#include <sstream>
#include <type_traits>
#include <atomic>
#include <locale>
#include <map>
#include <memory>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <shlobj.h>
#endif

namespace xrfg::autonomous {
std::string_view overlay_limit_text(std::uint32_t mask) noexcept {
    if(mask&4) return "OpenXR swapchain limit reached: the headset F10 menu could not open. Turn off unused overlays and retry F10. Settings remain available on the desktop.";
    if(mask&2) return "OpenXR swapchain limit reached: the OFXR meter could not be created. Turn off unused overlays and select the meter again.";
    if(mask&1) return "OpenXR swapchain limit reached: the OFXR FPS overlay could not be created. Turn off unused overlays and select it again.";
    return {};
}
std::string_view generation_status_text(int mode, int motion_source, GenerationState state) noexcept {
    switch (state) {
    case GenerationState::paused: return "Frame generation paused: real frames only";
    case GenerationState::waiting: return "Waiting for compatible frames; real frames only";
    case GenerationState::recovering: return "Bypass: priming fresh stereo history; real frames only";
    case GenerationState::busy: return "Bypass: capture or GPU output busy; real frames only";
    case GenerationState::unavailable: return "DLSS-G bypass: feature unavailable on this adapter/runtime or first NGX initialization";
    case GenerationState::runtime_missing: return "FSR bypass: frame-generation runtime missing";
    case GenerationState::initialization_failed: return "Bypass: frame-generation initialization failed";
    case GenerationState::dispatch_failed: return "Bypass: provider rejected generation; real frames only";
    case GenerationState::native_declined: return "DLSS-G bypass: NGX disabled interpolation for this pair; real frames only";
    case GenerationState::multi_frame_unsupported: return "DLSS-G: 3X unsupported on this adapter; using 2X";
    default: break;
    }
    const bool fallback = (mode == 0 || mode == 3) && motion_source == 1;
    switch (state) {
    case GenerationState::missing_motion:
        return fallback ? "Fallback to optical flow: no compatible game motion vectors" :
            "Bypass: no compatible game motion vectors; real frames only";
    case GenerationState::missing_depth:
        return fallback ? "Fallback to optical flow: native depth unavailable" :
            "Bypass: native depth missing or its convention is unknown; real frames only";
    case GenerationState::invalid_guides:
        return fallback ? "Fallback to optical flow: native guides rejected" :
            "Bypass: native guides rejected (frame/device/camera identity); real frames only";
    case GenerationState::invalid_stereo:
        return fallback ? "Fallback to optical flow: distinct stereo guides unavailable" :
            "Bypass: distinct guides required for both eyes; real frames only";
    case GenerationState::temporal_mismatch:
        return fallback ? "Fallback to optical flow: guide history is discontinuous" :
            "Bypass: guide history is discontinuous; real frames only";
    case GenerationState::output_mismatch:
        return fallback ? "Fallback to optical flow: upscaler output does not match XR color" :
            "Bypass: upscaler output does not match XR color; real frames only";
    case GenerationState::queue_mismatch:
        return fallback ? "Fallback to optical flow: guide queue ownership mismatch" :
            "Bypass: guide queue ownership mismatch; real frames only";
    default:
        if (mode == 4) return "RIFE: portable Python/CUDA interpolation, same-eye temporal pairs";
        if (mode == 3) return motion_source == 1 ? "Hybrid: game motion vectors + FidelityFX optical flow" :
            "Hybrid fallback: FidelityFX optical flow; no complete native stereo guides";
        if (mode == 1) return "FSR: native stereo motion and depth guides active";
        if (mode == 2) return "DLSS-G: native stereo motion and depth guides active";
        return motion_source == 1 ? "OFXR: using compatible game motion vectors (optical flow bypassed)" :
            "OFXR: optical flow active";
    }
}
namespace {
constexpr std::uint32_t kMagic = 0x41465952;
constexpr std::uint32_t kAbi = 138601;
std::atomic_uint overlay_limits{};
static_assert(offsetof(RuntimeStatus, provider_error)==80); // V611 IPC layout
static_assert(offsetof(RuntimeStatus, afw_running)==77); // V611 AFW activity field
static_assert(offsetof(RuntimeStatus, overlay_limit_mask)==84); // V611 overlay refusal field
struct Shared {
    std::uint32_t magic{};
    std::uint32_t abi{};
    std::uint32_t bytes{};
    Snapshot snapshot{};
    wchar_t configuration_file[32768]{};
    alignas(8) std::uint64_t visible_until_ms[4]{};
    alignas(8) std::uint64_t benchmark_metrics_until_ms{};
    Settings benchmark_saved{};
    BenchmarkOptions benchmark_options{};
    BenchmarkResultsSnapshot benchmark_results{};
    alignas(8) std::uint64_t benchmark_memory_request{};
    BenchmarkMemory benchmark_memory{};
    Keybinds keybinds{};
    std::uint64_t keybind_revision{1},keybind_capture_until{};
};
static_assert(std::is_trivially_copyable_v<Shared>);

float bounded(float value, float minimum, float maximum, float fallback) {
    return std::isfinite(value) ? std::clamp(value, minimum, maximum) : fallback;
}
std::string trim(std::string_view value) {
    const auto first = value.find_first_not_of(" \t\r");
    if (first == value.npos) return {};
    const auto last = value.find_last_not_of(" \t\r");
    return std::string(value.substr(first, last - first + 1));
}
constexpr std::array<std::string_view, kGenerationProfileCount> profile_sections{
    "[route.ofxr_fidelityfx]", "[route.ofxr_reference]", "[route.ofxr_new]",
    "[route.ofxr_djules]", "[route.fsr]", "[route.dlssg]", "[route.hybrid]", "[route.rife]"};
std::size_t selected_profile(const Settings& s) noexcept {
    if (s.frame_generation==4) return 7;
    if (s.frame_generation==3) return 6;
    return s.frame_generation == 0 ? static_cast<std::size_t>(std::clamp(s.backend, 0, 3)) :
        static_cast<std::size_t>(std::clamp(s.frame_generation, 1, 2) + 3);
}
GenerationPreferences active_preferences(const Settings& s) noexcept {
    return {s.motion_vectors, s.preset, s.scale, s.backward, s.separate_synthesis, s.lower_vram,
        s.prefer_fps, s.triple_frame_gen, s.native_scale, s.frame_multiplier,
        s.auto_multiplier, s.auto_allow_1x, s.auto_max_multiplier};
}
void restore_preferences(Settings& s) noexcept {
    const auto& p = s.generation_profiles[selected_profile(s)];
    s.motion_vectors = p.motion_vectors; s.preset = p.preset; s.scale = p.scale;
    s.backward = p.backward; s.separate_synthesis = p.separate_synthesis; s.lower_vram = p.lower_vram; s.prefer_fps = p.prefer_fps;
    s.triple_frame_gen = p.triple_frame_gen; s.native_scale = p.native_scale;
    s.frame_multiplier = p.frame_multiplier;
    s.auto_multiplier = p.auto_multiplier;
    s.auto_allow_1x = p.auto_allow_1x;
    s.auto_max_multiplier = p.auto_max_multiplier;
}
std::string configuration_text(const std::filesystem::path& path) {
    std::ifstream input(path,std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), {});
}
Settings load(const std::filesystem::path& path) {
    auto text=configuration_text(path);
    const auto global=global_configuration_path();
    if(!same_profile_file(path,global)) {
        // Override legacy game copies BEFORE sanitizing advanced-only choices.
        const auto advanced=parse_settings(configuration_text(global)).advanced_mode;
        text+="\n[ofxr]\nAdvancedMode="+std::to_string(advanced)+"\n";
    }
    return parse_settings(text);
}
std::string ascii_lower(std::string_view value) {
    std::string out(value);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}
std::string strip_cr(std::string line) {
    while (!line.empty() && line.back() == '\r') line.pop_back();
    return line;
}
std::string merge_sections(std::string_view old, std::string_view replacement) {
    std::vector<std::string> replaced;
    std::vector<std::string> fresh_lines;
    std::istringstream fresh{std::string(replacement)}; std::string line;
    while (std::getline(fresh,line)) {
        line = strip_cr(std::move(line));
        const auto clean=trim(line);
        if (clean.starts_with('[') && clean.ends_with(']'))
            replaced.push_back(ascii_lower(clean));
        if (clean.empty()) {
            if (!fresh_lines.empty() && !fresh_lines.back().empty()) fresh_lines.emplace_back();
        } else {
            fresh_lines.push_back(std::move(line));
        }
    }
    while (!fresh_lines.empty() && fresh_lines.back().empty()) fresh_lines.pop_back();

    std::vector<std::string> kept_lines;
    std::istringstream input{std::string(old)}; bool keep=true;
    while (std::getline(input,line)) {
        line = strip_cr(std::move(line));
        const auto clean=trim(line);
        if (clean.starts_with('[') && clean.ends_with(']')) {
            const auto key = ascii_lower(clean);
            keep=std::find(replaced.begin(),replaced.end(),key)==replaced.end();
            if (keep) {
                while (!kept_lines.empty() && kept_lines.back().empty()) kept_lines.pop_back();
                if (!kept_lines.empty()) kept_lines.emplace_back();
                kept_lines.push_back(std::move(line));
            }
            continue;
        }
        if (!keep) continue;
        if (clean.empty()) {
            if (!kept_lines.empty() && !kept_lines.back().empty()) kept_lines.emplace_back();
        } else {
            kept_lines.push_back(std::move(line));
        }
    }
    while (!kept_lines.empty() && kept_lines.back().empty()) kept_lines.pop_back();

    std::string result;
    result.reserve(old.size() + replacement.size() + 8);
    for (const auto& entry : kept_lines) {
        result += entry;
        result += '\n';
    }
    if (!kept_lines.empty() && !fresh_lines.empty()) result += '\n';
    for (const auto& entry : fresh_lines) {
        result += entry;
        result += '\n';
    }
    return result;
}
std::string update_section_key(std::string_view old, std::string_view section,
    std::string_view key, std::string_view value) {
    const std::string target_header = "[" + ascii_lower(trim(section)) + "]";
    const std::string target_key = ascii_lower(trim(key));
    const std::string entry = std::string(trim(key)) + "=" + std::string(value);
    std::vector<std::string> lines;
    std::istringstream input{std::string(old)};
    std::string line;
    bool in_target = false;
    bool section_found = false;
    bool key_updated = false;
    while (std::getline(input, line)) {
        line = strip_cr(std::move(line));
        const auto clean = trim(line);
        if (clean.starts_with('[') && clean.ends_with(']')) {
            if (in_target && !key_updated) {
                while (!lines.empty() && lines.back().empty()) lines.pop_back();
                lines.push_back(entry);
                key_updated = true;
            }
            in_target = ascii_lower(clean) == target_header;
            if (in_target) section_found = true;
            while (!lines.empty() && lines.back().empty()) lines.pop_back();
            if (!lines.empty()) lines.emplace_back();
            lines.push_back(std::move(line));
            continue;
        }
        if (clean.empty()) {
            if (!lines.empty() && !lines.back().empty()) lines.emplace_back();
            continue;
        }
        if (in_target && clean[0] != ';' && clean[0] != '#') {
            const auto eq = clean.find('=');
            if (eq != std::string::npos && ascii_lower(trim(std::string_view(clean).substr(0, eq))) == target_key) {
                if (!key_updated) {
                    lines.push_back(entry);
                    key_updated = true;
                }
                continue;
            }
        }
        lines.push_back(std::move(line));
    }
    while (!lines.empty() && lines.back().empty()) lines.pop_back();
    if (!key_updated) {
        if (!section_found) {
            if (!lines.empty()) lines.emplace_back();
            lines.push_back("[" + std::string(trim(section)) + "]");
        }
        lines.push_back(entry);
    }
    std::string result;
    result.reserve(old.size() + entry.size() + 32);
    for (const auto& out : lines) {
        result += out;
        result += '\n';
    }
    return result;
}
bool write_text_atomic(const std::filesystem::path& path, std::string_view text) {
    std::filesystem::create_directories(path.parent_path());
    auto temporary = path;
    static std::atomic_uint64_t temp_sequence{};
    const auto sequence = temp_sequence.fetch_add(1, std::memory_order_relaxed);
#ifdef _WIN32
    temporary += L".tmp-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(sequence);
#else
    temporary += ".tmp-" + std::to_string(sequence);
#endif
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output) return false;
        output.write(text.data(), static_cast<std::streamsize>(text.size()));
        output.close();
        if (!output) return false;
    }
#ifdef _WIN32
    bool success = false;
    for (int attempt = 0; attempt < 5; ++attempt) {
        if (MoveFileExW(temporary.c_str(), path.c_str(),
                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE) {
            success = true;
            break;
        }
        const DWORD error = GetLastError();
        if ((error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED &&
             error != ERROR_LOCK_VIOLATION) || attempt == 4) {
            break;
        }
        Sleep(15);
    }
    if (!success) DeleteFileW(temporary.c_str());
    return success;
#else
    std::error_code error;
    std::filesystem::rename(temporary, path, error);
    return !error;
#endif
}
bool save_sections(const std::filesystem::path& path, std::string_view sections) {
    return write_text_atomic(path, merge_sections(configuration_text(path), sections));
}
bool save(const Shared& shared, const Settings& value) {
    const std::filesystem::path file(shared.configuration_file);
    return save_sections(file,serialize_settings(value,same_profile_file(file,global_configuration_path())));
}
thread_local const std::filesystem::path* desktop_configuration{};
std::filesystem::path process_profile;
std::atomic_bool process_profile_bound{};
std::wstring profile_key(const std::filesystem::path& file) {
    auto value=file.lexically_normal().wstring();
#ifdef _WIN32
    for(auto& c:value)c=static_cast<wchar_t>(std::towlower(c));
#endif
    return value;
}
std::uint64_t path_identity(const std::filesystem::path& path) {
    std::uint64_t identity=14695981039346659037ULL;
    for (const auto c:profile_key(path)) {identity^=static_cast<std::uint64_t>(c);identity*=1099511628211ULL;}
    return identity;
}
#ifdef _WIN32
// Discovery only. Settings, leases and benchmark state use per-profile mappings.
struct DiscoveryState { DWORD pid{}; std::uint64_t heartbeat{}; wchar_t executable[260]{}; };
class Discovery {
    HANDLE mutex{},mapping{};
    DiscoveryState* data{};
public:
    Discovery() {
        const auto prefix=L"Local\\OFXRBridgeV667-discovery-"+std::to_wstring(path_identity(global_configuration_path()));
        mutex=CreateMutexW(nullptr,FALSE,(prefix+L"-mutex").c_str());
        mapping=CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,sizeof(DiscoveryState),(prefix+L"-data").c_str());
        if(mapping)data=static_cast<DiscoveryState*>(MapViewOfFile(mapping,FILE_MAP_ALL_ACCESS,0,0,sizeof(DiscoveryState)));
    }
    ~Discovery(){if(data)UnmapViewOfFile(data);if(mapping)CloseHandle(mapping);if(mutex)CloseHandle(mutex);}
    std::optional<ActiveGameProfile> observed() {
        if(!mutex || !data)return std::nullopt;
        const auto result=WaitForSingleObject(mutex,0);
        if(result!=WAIT_OBJECT_0 && result!=WAIT_ABANDONED)return std::nullopt;
        const auto state=*data;ReleaseMutex(mutex);
        const auto now=GetTickCount64();
        if(!state.pid || !state.heartbeat || now<state.heartbeat)return ActiveGameProfile{};
        const auto handle=OpenProcess(SYNCHRONIZE,FALSE,state.pid);
        if(!handle)return ActiveGameProfile{};
        const bool alive=WaitForSingleObject(handle,0)==WAIT_TIMEOUT;CloseHandle(handle);
        if(!alive)return ActiveGameProfile{};
        const std::filesystem::path name(state.executable);
        if(name!=name.filename())return ActiveGameProfile{};
        return ActiveGameProfile{game_configuration_path(name),state.pid};
    }
    std::filesystem::path active() {
        const auto value=observed();return value?value->file:std::filesystem::path{};
    }
    void report(const RuntimeStatus& status) {
        static std::atomic_uint64_t last{};
        if(status.sessions && status.heartbeat_ms-last.load(std::memory_order_relaxed)<250)return;
        last.store(status.heartbeat_ms,std::memory_order_relaxed);
        if(!process_profile_bound.load(std::memory_order_acquire) || !mutex || !data)return;
        const auto result=WaitForSingleObject(mutex,0);
        if(result!=WAIT_OBJECT_0 && result!=WAIT_ABANDONED)return;
        if(status.sessions) {
            data->pid=status.process_id;data->heartbeat=status.heartbeat_ms;
            auto name=process_profile.filename().wstring();
            if(name.ends_with(L".ini"))name.resize(name.size()-4);
            wcsncpy_s(data->executable,name.c_str(),_TRUNCATE);
        } else if(data->pid==status.process_id)*data={};
        ReleaseMutex(mutex);
    }
};
Discovery& discovery(){static Discovery value;return value;}
#endif

class Channel {
public:
    const bool global;
#ifdef _WIN32
    std::filesystem::path file_path;
    std::wstring mapping_name;
    HANDLE mutex{};
    HANDLE mapping{};
    Shared* data{};
    std::atomic<Shared*> published_data{};
    bool connect_locked() {
        if (data) return true;
        mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
            0, sizeof(Shared), mapping_name.c_str());
        if (!mapping) return false;
        auto* view = static_cast<Shared*>(MapViewOfFile(
            mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared)));
        if (!view) {
            CloseHandle(mapping);
            mapping = nullptr;
            return false;
        }
        if (view->magic != kMagic || view->abi != kAbi || view->bytes != sizeof(Shared)) {
            // A same-name object with another ABI is never overwritten or kept pinned open.
            if (view->magic != 0) {
                UnmapViewOfFile(view);
                CloseHandle(mapping);
                mapping = nullptr;
                return false;
            }
            auto initial = std::make_unique<Shared>();
            initial->magic = kMagic;
            initial->abi = kAbi;
            initial->bytes = sizeof(Shared);
            initial->snapshot.desired = load(file_path);
            wcsncpy_s(initial->configuration_file, file_path.c_str(), _TRUNCATE);
            *view = *initial;
        }
        data = view;
        published_data.store(view, std::memory_order_release);
        return true;
    }
    explicit Channel(const std::filesystem::path& file)
        : global(same_profile_file(file, global_configuration_path())),
          file_path(file) {
        // Profile identity and ABI are part of the mapping name, so version switches
        // never collide on an old-ABI section while the per-file mutex stays shared.
        const auto identity = path_identity(file);
        const auto prefix = L"Local\\OFXRBridgeV667-" + std::to_wstring(identity);
        mapping_name = prefix + L"-abi" + std::to_wstring(kAbi) + L"-control";
        mutex = CreateMutexW(nullptr, FALSE, (prefix + L"-mutex").c_str());
        if (!mutex) return;
        const DWORD waited = WaitForSingleObject(mutex, 2000);
        if (waited != WAIT_OBJECT_0 && waited != WAIT_ABANDONED) return;
        static_cast<void>(connect_locked());
        ReleaseMutex(mutex);
    }
    ~Channel() {
        published_data.store(nullptr, std::memory_order_release);
        if (data) UnmapViewOfFile(data);
        if (mapping) CloseHandle(mapping);
        if (mutex) CloseHandle(mutex);
    }
    Shared* view() const noexcept { return published_data.load(std::memory_order_acquire); }
    bool lock(unsigned milliseconds) {
        if (!mutex) return false;
        const DWORD waited = WaitForSingleObject(mutex, milliseconds);
        if (waited != WAIT_OBJECT_0 && waited != WAIT_ABANDONED) return false;
        if (!data && !connect_locked()) {
            ReleaseMutex(mutex);
            return false;
        }
        return true;
    }
    bool lock_file(unsigned milliseconds) {
        if (!mutex) return false;
        const DWORD waited = WaitForSingleObject(mutex, milliseconds);
        return waited == WAIT_OBJECT_0 || waited == WAIT_ABANDONED;
    }
    void unlock() { ReleaseMutex(mutex); }
#else
    std::mutex mutex;
    Shared storage{};
    explicit Channel(const std::filesystem::path& file):global(same_profile_file(file,global_configuration_path())) { storage.magic=kMagic;storage.abi=kAbi;storage.bytes=sizeof(Shared);storage.snapshot.desired=load(file);std::wcsncpy(storage.configuration_file,file.wstring().c_str(),32767); }
    Shared* data{&storage};
    Shared* view() const noexcept { return data; }
    bool lock(unsigned) { mutex.lock(); return true; }
    bool lock_file(unsigned) { mutex.lock(); return true; }
    void unlock() { mutex.unlock(); }
#endif
};
Channel& runtime_channel() {
    // Overlay objects can outlive ordinary static destructors during DLL detach.
    static auto* runtime=new Channel(process_profile);
    return *runtime;
}
Channel& profile_channel(const std::filesystem::path& file) {
    if(process_profile_bound.load(std::memory_order_acquire) && same_profile_file(file,process_profile))
        return runtime_channel();
    static auto* mutex=new std::mutex;
    static auto* instances=new std::map<std::wstring,std::unique_ptr<Channel>>;
    std::scoped_lock lock(*mutex);
    auto& instance=(*instances)[profile_key(file)];if(!instance)instance=std::make_unique<Channel>(file);
    return *instance;
}
Channel& channel() {
    if(process_profile_bound.load(std::memory_order_acquire))return runtime_channel();
    return profile_channel(configuration_path());
}
struct Lock {
    Channel& owner;
    bool acquired;
    explicit Lock(Channel& value, unsigned milliseconds = 0) : owner(value), acquired(value.lock(milliseconds)) {}
    ~Lock() { if (acquired) owner.unlock(); }
};
struct FileLock {
    Channel& owner;
    bool acquired;
    explicit FileLock(Channel& value, unsigned milliseconds = 0) : owner(value), acquired(value.lock_file(milliseconds)) {}
    ~FileLock() { if (acquired) owner.unlock(); }
};
Channel& keybind_channel() {static Channel value(global_configuration_path());return value;}
std::optional<bool> global_advanced_mode(unsigned wait_ms=0) noexcept {
    thread_local std::optional<bool> cached;
    try {auto& c=keybind_channel();Lock lock(c,wait_ms);
        if(lock.acquired)cached=c.data->snapshot.desired.advanced_mode;
        else if(wait_ms)return {};}
    catch(...){return {};}
    return cached;
}
} // namespace

KeybindSnapshot keybinds() noexcept {
    thread_local KeybindSnapshot cached;
    try {
        auto& c=keybind_channel();Lock lock(c);
        if(lock.acquired){cached.bindings=c.data->keybinds;cached.revision=c.data->keybind_revision;cached.suspended_until_ms=c.data->keybind_capture_until;}
#ifdef _WIN32
        cached.suspended=GetTickCount64()<cached.suspended_until_ms;
#endif
    } catch(...) {}
    return cached;
}
bool publish_keybinds(Keybinds value) noexcept {
    try {
        for(unsigned i=0;i<value.keys.size();++i){
            const auto k=value.keys[i];if(k.key>=256 || (k.modifiers&~15U))return false;
            if(k.key)for(unsigned j=0;j<i;++j)if(value.keys[j]==k)return false;
        }
        auto& c=keybind_channel();Lock lock(c,1000);if(!lock.acquired)return false;
        if(c.data->keybinds!=value){c.data->keybinds=value;++c.data->keybind_revision;}
        return true;
    } catch(...) {return false;}
}
bool suspend_keybinds(bool value) noexcept {
    try {
        auto& c=keybind_channel();Lock lock(c,1000);if(!lock.acquired)return false;
#ifdef _WIN32
        c.data->keybind_capture_until=value?GetTickCount64()+2000:0;
#endif
        return true;
    } catch(...) {return false;}
}

bool optical_multiplier_route(const Settings& s) noexcept {
    return (s.frame_generation == 0 && (s.independent_pacing || s.backend != 3)) || s.frame_generation == 3;
}
bool auto_multiplier_route(const Settings& s) noexcept {
    return s.independent_pacing && !s.ofr_enabled;
}
int generation_multiplier(const Settings& s) noexcept {
    if(s.ofr_enabled)return s.independent_pacing && (s.frame_generation==4?s.rife_multiplier:s.frame_multiplier)==4?4:2;
    if (s.auto_multiplier && auto_multiplier_route(s))
        return s.frame_generation == 1 ? 2 : std::clamp(s.auto_max_multiplier, 2, (optical_multiplier_route(s) || s.frame_generation == 4) ? 6 : 4);
    if (s.frame_generation == 4) return std::clamp(s.rife_multiplier, 2, 6);
    if (optical_multiplier_route(s)) return std::clamp(s.frame_multiplier, 2, 6);
    if (s.frame_generation == 2 && s.frame_multiplier == 4) return 4;
    return s.triple_frame_gen ? 3 : 2;
}
int runtime_multiplier(const Settings& s) noexcept {
    if(s.ofr_enabled)return 2;
    if (s.auto_multiplier && auto_multiplier_route(s)) {
        return s.frame_generation == 1 ? 2 : std::clamp(s.auto_max_multiplier, 2, (optical_multiplier_route(s) || s.frame_generation == 4) ? 6 : 4);
    }
    if (s.frame_generation == 4) return std::clamp(s.rife_multiplier, 2, 6);
    if (optical_multiplier_route(s)) return std::clamp(s.frame_multiplier, 2, 6);
    // Serial DLSS-G 3X keeps its own triple_frame_gen route; Independent
    // pacing disables poll_djules_pipeline and carries 3X/4X via rife_multiplier.
    if (s.frame_generation == 2)
        return s.frame_multiplier == 4 ? 4 : (s.independent_pacing && s.triple_frame_gen ? 3 : 2);
    return 2;
}
Settings sanitize(Settings value) noexcept {
    value.pacing_buffer=std::clamp(value.pacing_buffer,0,3);
    value.pacing_priority=std::clamp(value.pacing_priority,0,1);
    value.pacing_mode=std::clamp(value.pacing_mode,0,value.advanced_mode?2:1);
    value.benchmark_csv=true;
    value.independent_acquire_fix=true; // Retain the corrected acquire path; retired A/B key is ignored.
    if(!value.advanced_mode) {
        value.independent_pacing=true;
        const Settings defaults;
        value.ofr_swap=defaults.ofr_swap;
        value.backward=defaults.backward;
        value.rife_model=defaults.rife_model;value.rife_legacy=false;value.r19_camera=defaults.r19_camera;value.synthetic_camera=defaults.synthetic_camera;
        // Off is a visible primary choice. Reset only the hidden sub-modes.
        if(value.afw_mode>0)value.afw_mode=defaults.afw_mode;
        value.afw_debug=defaults.afw_debug;
        value.afw_clear_before_warping=defaults.afw_clear_before_warping;
        value.afw_ignore_motion_threshold=defaults.afw_ignore_motion_threshold;
        value.afw_depth_dilate_mode=defaults.afw_depth_dilate_mode;
        value.afw_shading_rate=defaults.afw_shading_rate;
        value.luke_advanced=defaults.luke_advanced;
        value.luke_osr_cover=defaults.luke_osr_cover;
        value.luke_osr_trim=defaults.luke_osr_trim;
        value.luke_osr_fill=defaults.luke_osr_fill;
    }
    if(!value.advanced_mode && value.frame_generation==0)value.motion_vectors=0;
    value.backend = std::clamp(value.backend, 0, 3);
    // Hybrid keeps an engine of its own, beside the OFXR one. 0.2.13 is a
    // pacing route as much as a flow, which Hybrid never takes.
    value.hybrid_backend = std::clamp(value.hybrid_backend, 0, 2);
    value.motion_vectors = std::clamp(value.motion_vectors, 0, 1);
    value.frame_generation = std::clamp(value.frame_generation, 0, 4);
    xrfg::constrain_radeon_routes(value,xrfg::rendering_gpu_vendor());
    // DLSS-G owns its generator. Do not inherit a previous OFXR presenter's
    // queue/history policy: benchmark and manual/INI/IPC selection must agree.
    if (value.frame_generation == 2) value.backend = 0;
    value.preset = std::clamp(value.preset, 0, 2);
    value.scale = std::clamp(value.scale, 0, value.frame_generation==4?6:3);
    value.separate_synthesis = std::clamp(value.separate_synthesis, 0, 1);
    value.lower_vram = std::clamp(value.lower_vram, 0, 1);
    value.separate_synthesis = value.lower_vram;
    value.native_scale = std::clamp(value.native_scale, 25, 100);
    value.frame_multiplier = !value.ofr_enabled && optical_multiplier_route(value)
        ? std::clamp(value.frame_multiplier, 2, 6)
        : (value.independent_pacing && value.ofr_enabled) || value.frame_generation == 2
        ? std::clamp(value.frame_multiplier, 2, 4) : 2;
    if (value.advanced_mode) {
        value.hybrid_mouse_cursor_sensitivity = std::clamp(value.hybrid_mouse_cursor_sensitivity, 0, 100);
        value.hybrid_mouse_cursor_max_size = std::clamp(value.hybrid_mouse_cursor_max_size, 1, 10);
        value.hybrid_mouse_cursor_tolerance = std::clamp(value.hybrid_mouse_cursor_tolerance, 0, 100);
    } else {
        value.hybrid_mouse_cursor_sensitivity = 50;
        value.hybrid_mouse_cursor_max_size = 3;
        value.hybrid_mouse_cursor_tolerance = 50;
        value.hybrid_mouse_cursor_debug = false;
    }
    value.hybrid_hud_strength = std::clamp(value.hybrid_hud_strength, 0, 100);
    value.hybrid_hud_margin = std::clamp(value.hybrid_hud_margin, 0, 3);
    value.auto_max_multiplier = value.frame_generation == 1 ? 2
        : std::clamp(value.auto_max_multiplier, 2, (optical_multiplier_route(value) || value.frame_generation == 4) ? 6 : 4);
    if (!value.independent_pacing) value.auto_multiplier = false;
    if (value.frame_generation == 1 && value.auto_multiplier) value.auto_allow_1x = true;
    // DLSS-G 4X holds 3X's switch on: a session that cannot run 4X runs 3X.
    if (value.frame_generation == 2 && value.frame_multiplier == 4) value.triple_frame_gen = true;
    value.afw_mode = std::clamp(value.afw_mode, 0, 3);
    value.afw_ignore_motion_threshold = bounded(value.afw_ignore_motion_threshold, 0.F, 16.F, 2.5F);
    value.afw_depth_dilate_mode = std::clamp(value.afw_depth_dilate_mode, 0, 2);
    value.afw_shading_rate = std::clamp(value.afw_shading_rate, 0, 8);
    if(value.afw_shading_rate==8)value.afw_shading_rate=4; // retired4x4 profiles migrate to2x2
    value.ofr_backend = std::clamp(value.ofr_backend, 0, 1);
    value.ofr_scale = std::clamp(value.ofr_scale, 0, 3);
    value.luke_osr = normalize_osr_reconstruction(value.luke_osr);
    value.luke_osr_cover = std::clamp(value.luke_osr_cover, 0, 8);
    value.luke_osr_trim = std::clamp(value.luke_osr_trim, 0, 2);
    value.luke_osr_fill = std::clamp(value.luke_osr_fill, 1, 8);
    value.nr_inject_point = std::clamp(value.nr_inject_point, 0, 2);
    if (value.nr_inject_point == 0 && !value.nr_before_sr) value.nr_inject_point = 1;
    else if (value.nr_inject_point != 0 && value.nr_before_sr) value.nr_inject_point = 0;
    value.nr_before_sr = (value.nr_inject_point == 0);
    value.nr_intensity = bounded(value.nr_intensity, 0.F, 2.F, 1.F);
    value.nr_preset = xrfg::neural_hosted::sanitize_preset(value.nr_preset);
    value.nr_style = std::clamp(value.nr_style, 0, 2);
    value.nr_local_structure = bounded(value.nr_local_structure, 0.F, 2.F, 1.F);
    value.nr_local_tone = bounded(value.nr_local_tone, 0.F, 2.F, 1.F);
    value.nr_global_tone = bounded(value.nr_global_tone, 0.F, 2.F, 1.F);
    value.nr_exposure_mode = std::clamp(value.nr_exposure_mode, 0, 2);
    value.nr_pass2_preset = xrfg::neural_hosted::sanitize_preset(value.nr_pass2_preset);
    value.nr_pass2_style = std::clamp(value.nr_pass2_style, 0, 2);
    value.nr_pass2_intensity = bounded(value.nr_pass2_intensity, 0.F, 2.F, 1.F);
    value.nr_pass2_local_structure = bounded(value.nr_pass2_local_structure, 0.F, 2.F, 1.F);
    value.nr_pass2_local_tone = bounded(value.nr_pass2_local_tone, 0.F, 2.F, 1.F);
    value.nr_skin_structure = bounded(value.nr_skin_structure, -1.F, 2.F, -1.F);
    value.nr_transfer_strength = bounded(value.nr_transfer_strength, 0.F, 2.F, 1.F);
    value.nr_colour_strength = bounded(value.nr_colour_strength, 0.F, 1.F, 1.F);
    value.nr_max_ratio = bounded(value.nr_max_ratio, 1.F, 8.F, 2.F);
    value.nr_working_scale = bounded(value.nr_working_scale, .25F, 1.F, 1.F);
    value.nr_white_point_scale = bounded(value.nr_white_point_scale, .25F, 4.F, 1.F);
    value.nr_debug_view = value.advanced_mode ? std::clamp(value.nr_debug_view, 0, 3) : 0;
    value.nr_compare = std::clamp(value.nr_compare, 0, 2);
    value.nr_compare_split = bounded(value.nr_compare_split, 0.F, 1.F, .5F);
    value.nr_compare_zoom = bounded(value.nr_compare_zoom, 1.F, 2.F, 1.F);
    value.foveated_mode = std::clamp(value.foveated_mode, 0, 1);
    value.foveated_center_width = bounded(value.foveated_center_width, .20F, .90F, .45F);
    value.foveated_center_height = bounded(value.foveated_center_height, .20F, .90F, .45F);
    value.foveated_offset_x = bounded(value.foveated_offset_x, -.25F, .25F, 0.F);
    value.foveated_offset_y = bounded(value.foveated_offset_y, -.25F, .25F, 0.F);
    value.foveated_transition = bounded(value.foveated_transition, .02F, .25F, .10F);
    value.foveated_history_guard = bounded(value.foveated_history_guard, 0.F, .15F, .06F);
    value.foveated_center_preset = std::clamp(value.foveated_center_preset, 0, xrfg::foveated::kCenterPresetCount - 1);
    value.foveated_periphery_preset = std::clamp(value.foveated_periphery_preset, 0, xrfg::foveated::kPeripheryPresetCount - 1);
    value.foveated_periphery_scale = xrfg::foveated::sanitize_periphery_scale(value.foveated_periphery_scale);
    value.foveated_gaze_smoothing = bounded(value.foveated_gaze_smoothing, 0.F, .90F, .35F);
    if(value.overlay_position<=0){value.overlay_enabled=false;value.overlay_position=6;}
    value.overlay_position = std::clamp(value.overlay_position, 1, 6);
    value.menu_scale = bounded(value.menu_scale, .5F, 1.25F, kDefaultMenuScale);
    value.menu_offset_x = bounded(value.menu_offset_x, -1.F, 1.F, 0.F);
    value.menu_offset_y = bounded(value.menu_offset_y, -1.F, 1.F, 0.F);
    // FSR and DLSS-G require engine guides. No optical-flow substitution is
    // silently offered for a guide-only generation backend.
    if (value.frame_generation > 0 && value.frame_generation < 4) value.motion_vectors = 1;
    value.rife_multiplier=std::clamp(value.rife_multiplier,2,value.ofr_enabled?4:6);
    value.rife_resolution=xrfg::rife_resolution_preset(value.rife_resolution);
    value.rife_anti_shimmer=std::clamp(value.rife_anti_shimmer,0,2);
    value.rife_model=std::clamp(value.rife_model,2,4); // retired Lite choices migrate to 4.6
    if(!value.advanced_mode)value.rife_model=3; // Basic mode always uses RIFE 4.4, including saved profiles.
    if(!value.advanced_mode || xrfg::radeon_gpu(xrfg::rendering_gpu_vendor()))value.rife_legacy=false;
    if(value.frame_generation==4){if(value.scale==1)value.scale=0;value.backend=2;value.motion_vectors=0;value.triple_frame_gen=false;value.backward=false;}
    // Legacy profiles only know the selected route. Keep its explicit values;
    // unseen routes start from their own defaults, never from another menu.
    if (!value.profiles_initialized) {
        value.generation_profiles = {};
        value.generation_profiles[7].scale=5; // RIFE defaults to exact1/6 motion inference.
        value.generation_profiles[6].scale=3; // Hybrid defaults to 25% flow resolution
    }
    value.profiles_initialized = true;
    value.generation_profiles[selected_profile(value)] = active_preferences(value);
    for (std::size_t i = 0; i < value.generation_profiles.size(); ++i) {
        auto& p = value.generation_profiles[i];
        p.motion_vectors = i == 7 ? 0 : i >= 4 ? 1 : std::clamp(p.motion_vectors, 0, 1);
        p.preset = std::clamp(p.preset, 0, 2); p.scale = std::clamp(p.scale, 0, i==7?6:3);
        p.separate_synthesis = std::clamp(p.separate_synthesis, 0, 1);
        p.lower_vram = std::clamp(p.lower_vram, 0, 1);
        p.separate_synthesis = p.lower_vram;
        p.native_scale = std::clamp(p.native_scale, 25, 100);
        // OFXR FidelityFX, 0.2.1 and 0.3.0, and Hybrid allow 2X-6X (non-AER);
        // DLSS-G and Independent AER stay capped at 4X. 0.2.13 keeps its own 3X.
        const bool optical_profile = i <= 2 || i == 6 || (value.independent_pacing && i == 3);
        p.frame_multiplier = !value.ofr_enabled && optical_profile
            ? std::clamp(p.frame_multiplier, 2, 6)
            : i == 5 || (value.independent_pacing && value.ofr_enabled)
            ? std::clamp(p.frame_multiplier, 2, 4) : 2;
        p.auto_max_multiplier = i == 4 ? 2 : std::clamp(p.auto_max_multiplier, 2, (optical_profile || i == 7) ? 6 : 4);
        if (!value.independent_pacing) p.auto_multiplier = false;
        if (i == 4 && p.auto_multiplier) p.auto_allow_1x = true;
        if(!value.advanced_mode) {
            const GenerationPreferences defaults;
            // Flow size and Slow/Medium are visible again. Hidden Fast and
            // backward settings must never survive in inactive game profiles.
            const bool flow=i<4 || i==6;
            const bool nvidia=(i>0 && i<4) || (i==6 && value.hybrid_backend!=0);
            if(!flow)p.scale=i==7?default_generation_profiles()[7].scale:defaults.scale;
            if(!nvidia || p.preset==2)p.preset=defaults.preset;
            p.backward=defaults.backward;
            if(i<4)p.motion_vectors=defaults.motion_vectors;
        }
    }
    restore_preferences(value);
    return value;
}

void select_generation(Settings& value, int generation, int ofxr_engine) noexcept {
    value = sanitize(value); // commit outgoing edits before restoring the target
    value.frame_generation = std::clamp(generation, 0, 4);
    value.backend = value.frame_generation == 2 ? 0 : std::clamp(ofxr_engine, 0, 3);
    restore_preferences(value);
}

Settings parse_settings(std::string_view text) {
    Settings value;
    int section = -2; // -1 ofxr, 0..5 generation profile, -2 ignored
    std::array<bool, kGenerationProfileCount> profile_seen{}, separation_seen{};
    bool flat_separation_seen{},pacing_seen{},flat_scale_seen{};
    // Before Hybrid had a flow resolution of its own, its FidelityFX flow ran
    // at a quarter per axis whatever its route said.
    bool hybrid_flow_revision_seen{};
    bool status_json_default_revision_seen{};
    bool nr_inject_point_seen{};
    bool nr_before_sr_seen{};
    int legacy_single_director=-1;
    std::istringstream input{std::string(text)};
    std::string line;
    while (std::getline(input, line)) {
        line = trim(line);
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line[0] == '[') {
            section = line == "[ofxr]" ? -1 : -2;
            for (std::size_t i = 0; i < profile_sections.size(); ++i)
                if (line == profile_sections[i]) { section = static_cast<int>(i); profile_seen[i] = true; }
            continue;
        }
        if (section == -2) continue;
        const auto equals = line.find('=');
        if (equals == line.npos) continue;
        const auto key = trim(std::string_view(line).substr(0, equals));
        const auto data = trim(std::string_view(line).substr(equals + 1));
        char* end = nullptr;
        const float number = std::strtof(data.c_str(), &end);
        if (!end || *end != '\0' || end == data.c_str() || !std::isfinite(number)) continue;
        // Bound before any float-to-integral conversion; hostile/unexpected
        // profile text must not produce an undefined out-of-range conversion.
        if (number < -1000000.F || number > 1000000.F) continue;
        if (section >= 0) {
            auto& profile = value.generation_profiles[static_cast<std::size_t>(section)];
            if(key=="separate_synthesis") separation_seen[static_cast<std::size_t>(section)]=true;
#define READ_PROFILE(name) if (key == #name) profile.name = static_cast<decltype(profile.name)>(number);
            READ_PROFILE(motion_vectors) READ_PROFILE(preset) READ_PROFILE(scale)
            READ_PROFILE(backward) READ_PROFILE(separate_synthesis) READ_PROFILE(lower_vram) READ_PROFILE(prefer_fps)
            READ_PROFILE(triple_frame_gen) READ_PROFILE(native_scale) READ_PROFILE(frame_multiplier)
            READ_PROFILE(auto_multiplier) READ_PROFILE(auto_allow_1x) READ_PROFILE(auto_max_multiplier)
#undef READ_PROFILE
            continue;
        }
        if(key=="separate_synthesis") flat_separation_seen=true;
        if(key=="pacing_mode") pacing_seen=true;
        if(key=="scale") flat_scale_seen=true;
        if(key=="hybrid_flow_revision") hybrid_flow_revision_seen=number>=1;
        if(key=="status_json_default_revision") status_json_default_revision_seen=number>=1;
        if(key=="nr_inject_point") nr_inject_point_seen=true;
        if(key=="nr_before_sr") nr_before_sr_seen=true;
        if(key=="AdvancedMode")value.advanced_mode=number!=0;
        if(key=="single_director") legacy_single_director=number!=0;
#define READ_FIELD(name) if (key == #name) value.name = static_cast<decltype(value.name)>(number);
        READ_FIELD(independent_pacing) READ_FIELD(independent_acquire_fix) READ_FIELD(pacing_buffer) READ_FIELD(pacing_priority) READ_FIELD(increase_buffer) READ_FIELD(enabled) READ_FIELD(afw_only) READ_FIELD(backend) READ_FIELD(motion_vectors)
        READ_FIELD(realvr_match_headset_aspect)
        READ_FIELD(frame_generation) READ_FIELD(rife_resolution) READ_FIELD(rife_multiplier) READ_FIELD(rife_model) READ_FIELD(rife_legacy) READ_FIELD(rife_anti_shimmer) READ_FIELD(hybrid_backend) READ_FIELD(preset) READ_FIELD(scale)
        READ_FIELD(pacing_mode) READ_FIELD(backward) READ_FIELD(separate_synthesis) READ_FIELD(lower_vram) READ_FIELD(prefer_fps)
        READ_FIELD(triple_frame_gen) READ_FIELD(native_scale) READ_FIELD(frame_multiplier) READ_FIELD(auto_multiplier) READ_FIELD(auto_allow_1x) READ_FIELD(auto_max_multiplier) READ_FIELD(hybrid_depth_search) READ_FIELD(hybrid_mouse_cursor_fix) READ_FIELD(hybrid_mouse_cursor_sensitivity) READ_FIELD(hybrid_mouse_cursor_max_size) READ_FIELD(hybrid_mouse_cursor_tolerance) READ_FIELD(hybrid_mouse_cursor_debug) READ_FIELD(hybrid_hud_fix) READ_FIELD(hybrid_hud_strength) READ_FIELD(hybrid_hud_margin) READ_FIELD(r19_camera) READ_FIELD(synthetic_camera)
        READ_FIELD(afw_mode) READ_FIELD(afw_debug) READ_FIELD(afw_clear_before_warping)
        READ_FIELD(afw_ignore_motion_threshold) READ_FIELD(afw_depth_dilate_mode) READ_FIELD(afw_shading_rate)
        READ_FIELD(ofr_enabled) READ_FIELD(ofr_backend) READ_FIELD(ofr_scale) READ_FIELD(ofr_swap)
        READ_FIELD(luke_osr) READ_FIELD(luke_osr_lower_quality) READ_FIELD(luke_osr_cover) READ_FIELD(luke_osr_trim) READ_FIELD(luke_osr_fill) READ_FIELD(luke_advanced)
        READ_FIELD(nr_enabled) READ_FIELD(nr_second_pass) READ_FIELD(nr_before_sr) READ_FIELD(nr_inject_point) READ_FIELD(nr_intensity)
        READ_FIELD(nr_second_pass_custom) READ_FIELD(nr_pass2_preset) READ_FIELD(nr_pass2_style)
        READ_FIELD(nr_pass2_intensity) READ_FIELD(nr_pass2_local_structure) READ_FIELD(nr_pass2_local_tone)
        READ_FIELD(nr_global_tone) READ_FIELD(nr_exposure_mode)
        READ_FIELD(nr_preset) READ_FIELD(nr_style) READ_FIELD(nr_local_structure)
        READ_FIELD(nr_local_tone) READ_FIELD(nr_skin_structure) READ_FIELD(nr_auto_mask)
        READ_FIELD(nr_transfer_strength) READ_FIELD(nr_colour_strength)
        READ_FIELD(nr_max_ratio) READ_FIELD(nr_working_scale) READ_FIELD(nr_white_point_scale)
        READ_FIELD(nr_debug_view) READ_FIELD(nr_compare) READ_FIELD(nr_compare_split)
        READ_FIELD(nr_compare_zoom) READ_FIELD(nr_compare_swap)
        READ_FIELD(foveated_enabled) READ_FIELD(foveated_mode)
        READ_FIELD(foveated_center_width) READ_FIELD(foveated_center_height)
        READ_FIELD(foveated_offset_x) READ_FIELD(foveated_offset_y)
        READ_FIELD(foveated_transition) READ_FIELD(foveated_history_guard)
        READ_FIELD(foveated_center_preset) READ_FIELD(foveated_periphery_preset)
        READ_FIELD(foveated_periphery_scale) READ_FIELD(foveated_debug_box)
        READ_FIELD(foveated_use_optical_center) READ_FIELD(foveated_swap_eyes) READ_FIELD(foveated_gaze_smoothing)
        READ_FIELD(foveated_elliptical_mask) READ_FIELD(foveated_nr) READ_FIELD(foveated_synthesis)
        READ_FIELD(diagnostics) READ_FIELD(status_json) READ_FIELD(benchmark_csv) READ_FIELD(benchmark_auto_pick) READ_FIELD(overlay_enabled) READ_FIELD(overlay_position) READ_FIELD(confine_cursor)
        READ_FIELD(menu_scale) READ_FIELD(menu_offset_x) READ_FIELD(menu_offset_y)
        READ_FIELD(luke_shared_swapchains)
#undef READ_FIELD
    }
    if(nr_inject_point_seen) value.nr_before_sr = (value.nr_inject_point == 0);
    else if(nr_before_sr_seen) value.nr_inject_point = value.nr_before_sr ? 0 : 1;
    if(value.frame_generation==4 && !flat_scale_seen)value.scale=value.generation_profiles[7].scale;
    if(!hybrid_flow_revision_seen) {
        // The resolution Hybrid ran at, not the unused one its route held.
        value.generation_profiles[6].scale=3;
        if(value.frame_generation==3)value.scale=value.generation_profiles[6].scale;
    }
    if(!status_json_default_revision_seen) {
        // Pre-v1281 profiles serialized the old off default (status_json=0);
        // migrate them once to default-on while preserving future opt-outs.
        value.status_json=true;
    }
    if(!pacing_seen && legacy_single_director>=0)value.pacing_mode=legacy_single_director?1:2;
    if(!flat_separation_seen) value.separate_synthesis=value.lower_vram;
    value.lower_vram = value.lower_vram > 0 || value.separate_synthesis > 0;
    for(std::size_t i=0;i<profile_seen.size();++i)
        if(!separation_seen[i]) value.generation_profiles[i].separate_synthesis=value.generation_profiles[i].lower_vram;
    for(auto& profile:value.generation_profiles)
        profile.lower_vram = profile.lower_vram > 0 || profile.separate_synthesis > 0;
    if (std::any_of(profile_seen.begin(), profile_seen.end(), [](bool seen) { return seen; })) {
        value.profiles_initialized = true;
        if (profile_seen[selected_profile(value)]) restore_preferences(value);
    }
    return sanitize(value);
}

std::string serialize_settings(const Settings& settings,bool include_global_ui) {
    const Settings value = sanitize(settings);
    std::ostringstream output;
    output << "[ofxr]\n" << std::setprecision(9);
    if(include_global_ui)output<<"AdvancedMode="<<value.advanced_mode<<'\n';
#define WRITE_FIELD(name) output << #name << '=' << value.name << '\n';
    WRITE_FIELD(independent_pacing) WRITE_FIELD(independent_acquire_fix) WRITE_FIELD(pacing_buffer) WRITE_FIELD(pacing_priority) WRITE_FIELD(increase_buffer) WRITE_FIELD(enabled) WRITE_FIELD(afw_only) WRITE_FIELD(backend) WRITE_FIELD(motion_vectors)
    WRITE_FIELD(realvr_match_headset_aspect)
    WRITE_FIELD(frame_generation) WRITE_FIELD(rife_resolution) WRITE_FIELD(rife_multiplier) WRITE_FIELD(rife_model) WRITE_FIELD(rife_legacy) WRITE_FIELD(rife_anti_shimmer) WRITE_FIELD(hybrid_backend) WRITE_FIELD(preset) WRITE_FIELD(scale)
    WRITE_FIELD(pacing_mode) WRITE_FIELD(backward) WRITE_FIELD(separate_synthesis) WRITE_FIELD(lower_vram) WRITE_FIELD(prefer_fps)
    WRITE_FIELD(triple_frame_gen) WRITE_FIELD(native_scale) WRITE_FIELD(frame_multiplier) WRITE_FIELD(auto_multiplier) WRITE_FIELD(auto_allow_1x) WRITE_FIELD(auto_max_multiplier) WRITE_FIELD(hybrid_depth_search) WRITE_FIELD(hybrid_mouse_cursor_fix) WRITE_FIELD(hybrid_mouse_cursor_sensitivity) WRITE_FIELD(hybrid_mouse_cursor_max_size) WRITE_FIELD(hybrid_mouse_cursor_tolerance) WRITE_FIELD(hybrid_mouse_cursor_debug) WRITE_FIELD(hybrid_hud_fix) WRITE_FIELD(hybrid_hud_strength) WRITE_FIELD(hybrid_hud_margin) WRITE_FIELD(r19_camera) WRITE_FIELD(synthetic_camera)
    WRITE_FIELD(afw_mode) WRITE_FIELD(afw_debug) WRITE_FIELD(afw_clear_before_warping)
    WRITE_FIELD(afw_ignore_motion_threshold) WRITE_FIELD(afw_depth_dilate_mode) WRITE_FIELD(afw_shading_rate)
    WRITE_FIELD(ofr_enabled) WRITE_FIELD(ofr_backend) WRITE_FIELD(ofr_scale) WRITE_FIELD(ofr_swap)
        WRITE_FIELD(luke_osr) WRITE_FIELD(luke_osr_lower_quality) WRITE_FIELD(luke_osr_cover) WRITE_FIELD(luke_osr_trim) WRITE_FIELD(luke_osr_fill) WRITE_FIELD(luke_advanced)
    WRITE_FIELD(nr_enabled) WRITE_FIELD(nr_second_pass) WRITE_FIELD(nr_before_sr) WRITE_FIELD(nr_inject_point) WRITE_FIELD(nr_intensity)
    WRITE_FIELD(nr_second_pass_custom) WRITE_FIELD(nr_pass2_preset) WRITE_FIELD(nr_pass2_style)
    WRITE_FIELD(nr_pass2_intensity) WRITE_FIELD(nr_pass2_local_structure) WRITE_FIELD(nr_pass2_local_tone)
    WRITE_FIELD(nr_global_tone) WRITE_FIELD(nr_exposure_mode)
    WRITE_FIELD(nr_preset) WRITE_FIELD(nr_style) WRITE_FIELD(nr_local_structure)
    WRITE_FIELD(nr_local_tone) WRITE_FIELD(nr_skin_structure) WRITE_FIELD(nr_auto_mask)
    WRITE_FIELD(nr_transfer_strength) WRITE_FIELD(nr_colour_strength)
    WRITE_FIELD(nr_max_ratio) WRITE_FIELD(nr_working_scale) WRITE_FIELD(nr_white_point_scale)
    WRITE_FIELD(nr_debug_view) WRITE_FIELD(nr_compare) WRITE_FIELD(nr_compare_split)
    WRITE_FIELD(nr_compare_zoom) WRITE_FIELD(nr_compare_swap)
    WRITE_FIELD(foveated_enabled) WRITE_FIELD(foveated_mode)
    WRITE_FIELD(foveated_center_width) WRITE_FIELD(foveated_center_height)
    WRITE_FIELD(foveated_offset_x) WRITE_FIELD(foveated_offset_y)
    WRITE_FIELD(foveated_transition) WRITE_FIELD(foveated_history_guard)
    WRITE_FIELD(foveated_center_preset) WRITE_FIELD(foveated_periphery_preset)
    WRITE_FIELD(foveated_periphery_scale) WRITE_FIELD(foveated_debug_box)
    WRITE_FIELD(foveated_use_optical_center) WRITE_FIELD(foveated_swap_eyes) WRITE_FIELD(foveated_gaze_smoothing)
    WRITE_FIELD(foveated_elliptical_mask) WRITE_FIELD(foveated_nr) WRITE_FIELD(foveated_synthesis)
    WRITE_FIELD(diagnostics) WRITE_FIELD(status_json) WRITE_FIELD(benchmark_csv) WRITE_FIELD(benchmark_auto_pick) WRITE_FIELD(overlay_enabled) WRITE_FIELD(overlay_position) WRITE_FIELD(confine_cursor)
    WRITE_FIELD(menu_scale) WRITE_FIELD(menu_offset_x) WRITE_FIELD(menu_offset_y)
    WRITE_FIELD(luke_shared_swapchains)
#undef WRITE_FIELD
    output << "hybrid_flow_revision=1\n";
    output << "status_json_default_revision=1\n";
    for (std::size_t i = 0; i < profile_sections.size(); ++i) {
        output << '\n' << profile_sections[i] << '\n';
        const auto& p = value.generation_profiles[i];
#define WRITE_PROFILE(name) output << #name << '=' << p.name << '\n';
        WRITE_PROFILE(motion_vectors) WRITE_PROFILE(preset) WRITE_PROFILE(scale)
        WRITE_PROFILE(backward) WRITE_PROFILE(separate_synthesis) WRITE_PROFILE(lower_vram) WRITE_PROFILE(prefer_fps)
        WRITE_PROFILE(triple_frame_gen) WRITE_PROFILE(native_scale) WRITE_PROFILE(frame_multiplier)
        WRITE_PROFILE(auto_multiplier) WRITE_PROFILE(auto_allow_1x) WRITE_PROFILE(auto_max_multiplier)
#undef WRITE_PROFILE
    }
    return output.str();
}

std::uint32_t control_channel_abi() noexcept { return kAbi; }
std::filesystem::path global_configuration_path() {
#ifdef _WIN32
    std::vector<wchar_t> override_directory(32768);
    const auto override_length = GetEnvironmentVariableW(L"OFXR_BRIDGE_PROFILE_DIR",
        override_directory.data(), static_cast<DWORD>(override_directory.size()));
    if (override_length && override_length < override_directory.size()) {
        const std::filesystem::path override_path(override_directory.data());
        if (override_path.is_absolute()) return override_path / L"ofxr-bridge.ini";
    }
    PWSTR local = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, KF_FLAG_DEFAULT, nullptr, &local)))
        throw std::runtime_error("Local application data is unavailable");
    std::filesystem::path result(local);
    CoTaskMemFree(local);
    return result / L"ofxr-bridge" / L"ofxr-bridge.ini";
#else
    const auto* local = std::getenv("XDG_CONFIG_HOME");
    return std::filesystem::path(local ? local : ".") / "ofxr-bridge" / "ofxr-bridge.ini";
#endif
}

std::filesystem::path common_folder(){return global_configuration_path().parent_path();}
std::filesystem::path game_configuration_path(const std::filesystem::path& executable) {
    auto name=executable.filename();
    if(name.empty() || name==L"." || name==L"..")throw std::runtime_error("Invalid game executable name");
    name+=L".ini";return common_folder()/L"Profiles"/name;
}
std::filesystem::path configuration_path() {
    if(process_profile_bound.load(std::memory_order_acquire))return process_profile;
    if(desktop_configuration)return *desktop_configuration;
#ifdef _WIN32
    if(const auto active=discovery().active();!active.empty())return active;
#endif
    return global_configuration_path();
}
ScopedConfigurationSelection::ScopedConfigurationSelection() noexcept
    :previous_(desktop_configuration) {desktop_configuration=nullptr;}
ScopedConfigurationSelection::ScopedConfigurationSelection(const std::filesystem::path& file) noexcept
    :previous_(desktop_configuration) {desktop_configuration=&file;}
ScopedConfigurationSelection::~ScopedConfigurationSelection() {desktop_configuration=previous_;}
void ScopedConfigurationSelection::select(const std::filesystem::path& file) noexcept {desktop_configuration=&file;}
bool same_profile_file(const std::filesystem::path& a,const std::filesystem::path& b) {
    return profile_key(a)==profile_key(b);
}
bool is_saved_game_profile(const std::filesystem::path& file) noexcept {
    try {
        const auto folder=common_folder()/L"Profiles";
        if(!same_profile_file(file.parent_path(),folder))return false;
        auto extension=file.extension().wstring();for(auto& c:extension)c=static_cast<wchar_t>(std::towlower(c));
        if(extension!=L".ini")return false;
        std::error_code error;
        if(!std::filesystem::is_regular_file(file,error) || error)return false;
        const auto canonical_file=std::filesystem::weakly_canonical(file,error);if(error)return false;
        const auto canonical_folder=std::filesystem::weakly_canonical(folder,error);
        return !error && same_profile_file(canonical_file.parent_path(),canonical_folder);
    }catch(...){return false;}
}
std::vector<std::filesystem::path> saved_game_profiles() noexcept {
    std::vector<std::filesystem::path> files;
    try {
        std::error_code error;
        for(std::filesystem::directory_iterator it(common_folder()/L"Profiles",error),end;!error && it!=end;it.increment(error))
            if(is_saved_game_profile(it->path()))files.push_back(it->path());
        std::sort(files.begin(),files.end(),[](const auto& a,const auto& b){return profile_key(a.filename())<profile_key(b.filename());});
    }catch(...){}
    return files;
}
std::optional<ActiveGameProfile> active_game_profile() noexcept {
    try {
#ifdef _WIN32
        return discovery().observed();
#else
        return ActiveGameProfile{};
#endif
    }catch(...){return std::nullopt;}
}

bool initialize_game_configuration(const std::filesystem::path& executable) noexcept {
    try {
        if(process_profile_bound.load(std::memory_order_acquire))return true;
        auto game=executable;
#ifdef _WIN32
        if(game.empty()) {std::vector<wchar_t> name(32768);const auto size=GetModuleFileNameW(nullptr,name.data(),static_cast<DWORD>(name.size()));if(!size || size>=name.size())return false;game=name.data();}
#endif
        const auto file=game_configuration_path(game);
        // Serialize only game settings. Never clone tray/benchmark/driver state.
        // A dedicated creation mutex prevents two simultaneous first launches
        // overwriting one another's freshly created profile.
#ifdef _WIN32
        const auto name=L"Local\\OFXRBridgeV667-create-"+std::to_wstring(path_identity(file));
        HANDLE mutex=CreateMutexW(nullptr,FALSE,name.c_str());if(!mutex)return false;
        struct CreationGuard {HANDLE handle;bool locked{};~CreationGuard(){if(locked)ReleaseMutex(handle);CloseHandle(handle);}} guard{mutex};
        const auto waited=WaitForSingleObject(mutex,2000);
        if(waited!=WAIT_OBJECT_0 && waited!=WAIT_ABANDONED)return false;
        guard.locked=true;
#endif
        bool ok=true;
        if(std::filesystem::exists(file) && !std::filesystem::is_regular_file(file))return false;
        if(!std::filesystem::exists(file)) {
            auto text=serialize_settings(load(global_configuration_path()));
#ifdef _WIN32
            const auto preset=GetPrivateProfileIntW(L"dlssg",L"preset",1,global_configuration_path().c_str());
            text+="\n[dlssg]\npreset="+std::to_string(preset==0?0:preset==3?3:1)+"\n";
#endif
            ok=save_sections(file,text);
        }
        if(!ok)return false;
        process_profile=file;process_profile_bound.store(true,std::memory_order_release);
        auto& c=channel();Lock lock(c,2000);if(!lock.acquired)return false;
        // A desktop peer may have kept this mapping alive since the previous
        // game launch. Disk is authoritative at each new process start.
        const auto desired=load(file);
        if(c.data->snapshot.desired!=desired){c.data->snapshot.desired=desired;++c.data->snapshot.revision;}
        return true;
    }catch(...){return false;}
}
bool reset_to_defaults() noexcept {
    try {
        const auto advanced=global_advanced_mode(2000);if(!advanced)return false;
        auto& c=channel();Lock lock(c,2000);if(!lock.acquired)return false;
        Settings defaults;defaults.advanced_mode=*advanced;const auto desired=sanitize(defaults);
        if(!save_sections(c.data->configuration_file,serialize_settings(desired,
            same_profile_file(c.data->configuration_file,global_configuration_path()))+"\n[dlssg]\npreset=1\n"))return false;
        auto& s=c.data->snapshot;
        if(benchmark_active(s.benchmark)) {s.benchmark.phase=BenchmarkPhase::stopped;std::snprintf(s.benchmark.message,sizeof(s.benchmark.message),"Stopped by Reset to defaults.");}
        s.desired=desired;++s.revision;return true;
    }catch(...){return false;}
}

bool write_configuration_sections(const std::filesystem::path& path, std::string_view sections) noexcept {
    try { auto& c=profile_channel(path);FileLock lock(c,2000);return lock.acquired && save_sections(path,sections); }
    catch (...) { return false; }
}
bool set_configuration_key(const std::filesystem::path& path, std::string_view section,
    std::string_view key, std::string_view value) noexcept {
    try {
        if (trim(section).empty() || trim(key).empty()) return false;
        auto& c = profile_channel(path);
        FileLock lock(c, 2000);
        if (!lock.acquired) return false;
        return write_text_atomic(path, update_section_key(configuration_text(path), section, key, value));
    } catch (...) { return false; }
}
bool initialize_user_configuration() noexcept {
    try {
        const auto file=global_configuration_path();
        if(std::filesystem::exists(file))return std::filesystem::is_regular_file(file);
        const auto defaults=sanitize(Settings{});
        const auto settings=serialize_settings(defaults,true);
        if(!save_sections(file,settings))return false;
        return true;
    } catch (...) {return false;}
}
bool benchmark_enabled() noexcept {
#ifdef _WIN32
    try {
        const auto ini = global_configuration_path();
        WIN32_FILE_ATTRIBUTE_DATA attrs{};
        const bool exists = GetFileAttributesExW(ini.c_str(), GetFileExInfoStandard, &attrs) != FALSE;
        static std::mutex cache_mutex;
        static std::filesystem::path cached_path;
        static FILETIME cached_mtime{};
        static DWORD cached_size{};
        static bool cached_exists{};
        static bool cached_value{};
        std::scoped_lock lock(cache_mutex);
        if (cached_path == ini && cached_exists == exists &&
            (!exists || (cached_mtime.dwLowDateTime == attrs.ftLastWriteTime.dwLowDateTime &&
                         cached_mtime.dwHighDateTime == attrs.ftLastWriteTime.dwHighDateTime &&
                         cached_size == attrs.nFileSizeLow))) {
            return cached_value;
        }
        const bool value = exists &&
            GetPrivateProfileIntW(L"ofxr", L"AdvancedMode", 0, ini.c_str()) != 0;
        cached_path = ini;
        cached_exists = exists;
        cached_mtime = attrs.ftLastWriteTime;
        cached_size = attrs.nFileSizeLow;
        cached_value = value;
        return value;
    }
    catch (...) {}
#endif
    return false;
}

Snapshot snapshot() noexcept {
    try {
        auto& connection = channel();
        const bool global=connection.global;
        const auto advanced=global?std::optional<bool>{}:global_advanced_mode();
        // A frame thread never waits for disk publication from the panel.
        // Retain the last coherent settings while another peer holds the lock.
        thread_local Snapshot last_good{};
        thread_local Channel* last_channel{};
        thread_local std::uint64_t checked_revision{};
        if(last_channel!=&connection) {
            auto* view=connection.view();
            last_good={load(view ? std::filesystem::path(view->configuration_file) : global_configuration_path()),1,{},false};
            last_channel=&connection;checked_revision=0;
        }
        Lock lock(connection);
        if (lock.acquired) {
            auto& shared=connection.data->snapshot;
            const bool policy=advanced.value_or(shared.desired.advanced_mode);
            if(policy!=shared.desired.advanced_mode || (!policy && checked_revision!=shared.revision)) {
                auto desired=shared.desired;desired.advanced_mode=policy;desired=sanitize(desired);
                if(desired!=shared.desired) {
                    if(benchmark_active(shared.benchmark)) {
                        // A policy change must not leave the last trial's
                        // visible generator/pacing choices selected either.
                        desired=connection.data->benchmark_saved;
                        desired.advanced_mode=policy;desired=sanitize(desired);
                        shared.benchmark.phase=BenchmarkPhase::stopped;
                        shared.benchmark.requested_ms=GetTickCount64();
                        std::snprintf(shared.benchmark.message,sizeof(shared.benchmark.message),"Stopped because Advanced mode changed; original visible settings restored.");
                    }
                    shared.desired=desired;++shared.revision;
                }
            }
            checked_revision=shared.revision;last_good=shared;
        }
        // A busy mapping keeps its last coherent policy/settings together.
        // The next successful read publishes the policy reset as a revision,
        // so the existing runtime apply/drain path cannot miss the change.
        Snapshot result = last_good;
#ifdef _WIN32
        const auto now = GetTickCount64();
        result.connected = result.runtime.sessions != 0 && result.runtime.process_id != 0 &&
            now >= result.runtime.heartbeat_ms && now - result.runtime.heartbeat_ms < 5000;
#endif
        xrfg::constrain_radeon_routes(result.desired,xrfg::settings_gpu_vendor(result));
        return result;
    } catch (...) { return {}; }
}

bool request(Settings desired) noexcept {
    try {
        auto& connection = channel();
        if(!connection.global) {const auto advanced=global_advanced_mode(2000);if(!advanced)return false;desired.advanced_mode=*advanced;}
        desired = sanitize(desired);
        Lock lock(connection, 2000);
        if (!lock.acquired) return false;
        xrfg::select_luke_reconstruction_generator(desired, connection.data->snapshot.runtime);
        if (!save(*connection.data,desired)) return false;
        if (connection.data->snapshot.desired != desired) {
            if(benchmark_active(connection.data->snapshot.benchmark)) {
                auto& b=connection.data->snapshot.benchmark;b.phase=BenchmarkPhase::stopped;
                b.requested_ms=GetTickCount64();
                std::snprintf(b.message,sizeof(b.message),"Stopped by a manual settings change; your edit is kept.");
            }
            connection.data->snapshot.desired = desired;
            ++connection.data->snapshot.revision;
        }
        return true;
    } catch (...) { return false; }
}

Settings merge_changes(Settings current, const Settings& prior, const Settings& edited) noexcept {
    current = sanitize(current);
    const auto base = sanitize(prior), desired = sanitize(edited);
    for (std::size_t i = 0; i < kGenerationProfileCount; ++i) {
        auto& p = current.generation_profiles[i];
        const auto& b = base.generation_profiles[i];
        const auto& d = desired.generation_profiles[i];
#define MERGE_PROFILE(name) if (b.name != d.name) p.name = d.name;
        MERGE_PROFILE(motion_vectors) MERGE_PROFILE(preset) MERGE_PROFILE(scale)
        MERGE_PROFILE(backward) MERGE_PROFILE(separate_synthesis) MERGE_PROFILE(lower_vram) MERGE_PROFILE(prefer_fps)
        MERGE_PROFILE(triple_frame_gen) MERGE_PROFILE(native_scale) MERGE_PROFILE(frame_multiplier)
        MERGE_PROFILE(auto_multiplier) MERGE_PROFILE(auto_allow_1x) MERGE_PROFILE(auto_max_multiplier)
#undef MERGE_PROFILE
    }
#define MERGE_FIELD(name) if (base.name != desired.name) current.name = desired.name;
    MERGE_FIELD(independent_pacing) MERGE_FIELD(independent_acquire_fix) MERGE_FIELD(pacing_buffer) MERGE_FIELD(pacing_priority) MERGE_FIELD(increase_buffer) MERGE_FIELD(afw_only) MERGE_FIELD(pacing_mode) MERGE_FIELD(enabled) MERGE_FIELD(backend) MERGE_FIELD(frame_generation) MERGE_FIELD(rife_resolution) MERGE_FIELD(rife_multiplier) MERGE_FIELD(rife_model) MERGE_FIELD(rife_legacy) MERGE_FIELD(rife_anti_shimmer) MERGE_FIELD(hybrid_backend) MERGE_FIELD(hybrid_depth_search) MERGE_FIELD(hybrid_mouse_cursor_fix) MERGE_FIELD(hybrid_mouse_cursor_sensitivity) MERGE_FIELD(hybrid_mouse_cursor_max_size) MERGE_FIELD(hybrid_mouse_cursor_tolerance) MERGE_FIELD(hybrid_mouse_cursor_debug) MERGE_FIELD(hybrid_hud_fix) MERGE_FIELD(hybrid_hud_strength) MERGE_FIELD(hybrid_hud_margin) MERGE_FIELD(r19_camera) MERGE_FIELD(synthetic_camera)
    MERGE_FIELD(afw_mode) MERGE_FIELD(afw_debug) MERGE_FIELD(afw_clear_before_warping)
    MERGE_FIELD(afw_ignore_motion_threshold) MERGE_FIELD(afw_depth_dilate_mode) MERGE_FIELD(afw_shading_rate)
    MERGE_FIELD(ofr_enabled) MERGE_FIELD(ofr_backend) MERGE_FIELD(ofr_scale) MERGE_FIELD(ofr_swap)
    MERGE_FIELD(realvr_match_headset_aspect)
        MERGE_FIELD(luke_osr) MERGE_FIELD(luke_osr_lower_quality) MERGE_FIELD(luke_osr_cover) MERGE_FIELD(luke_osr_trim) MERGE_FIELD(luke_osr_fill) MERGE_FIELD(luke_advanced)
    MERGE_FIELD(nr_enabled) MERGE_FIELD(nr_second_pass) MERGE_FIELD(nr_before_sr) MERGE_FIELD(nr_inject_point) MERGE_FIELD(nr_intensity)
    if (base.nr_inject_point != desired.nr_inject_point) current.nr_before_sr = (current.nr_inject_point == 0);
    else if (base.nr_before_sr != desired.nr_before_sr) current.nr_inject_point = desired.nr_before_sr ? 0 : 1;
    MERGE_FIELD(nr_second_pass_custom) MERGE_FIELD(nr_pass2_preset) MERGE_FIELD(nr_pass2_style)
    MERGE_FIELD(nr_pass2_intensity) MERGE_FIELD(nr_pass2_local_structure) MERGE_FIELD(nr_pass2_local_tone)
    MERGE_FIELD(nr_global_tone) MERGE_FIELD(nr_exposure_mode)
    MERGE_FIELD(nr_preset) MERGE_FIELD(nr_style) MERGE_FIELD(nr_local_structure)
    MERGE_FIELD(nr_local_tone) MERGE_FIELD(nr_skin_structure) MERGE_FIELD(nr_auto_mask)
    MERGE_FIELD(nr_transfer_strength) MERGE_FIELD(nr_colour_strength)
    MERGE_FIELD(nr_max_ratio) MERGE_FIELD(nr_working_scale) MERGE_FIELD(nr_white_point_scale)
    MERGE_FIELD(nr_debug_view) MERGE_FIELD(nr_compare) MERGE_FIELD(nr_compare_split)
    MERGE_FIELD(nr_compare_zoom) MERGE_FIELD(nr_compare_swap)
    MERGE_FIELD(foveated_enabled) MERGE_FIELD(foveated_mode)
    MERGE_FIELD(foveated_center_width) MERGE_FIELD(foveated_center_height)
    MERGE_FIELD(foveated_offset_x) MERGE_FIELD(foveated_offset_y)
    MERGE_FIELD(foveated_transition) MERGE_FIELD(foveated_history_guard)
    MERGE_FIELD(foveated_center_preset) MERGE_FIELD(foveated_periphery_preset)
    MERGE_FIELD(foveated_periphery_scale) MERGE_FIELD(foveated_debug_box)
    MERGE_FIELD(foveated_use_optical_center) MERGE_FIELD(foveated_swap_eyes) MERGE_FIELD(foveated_gaze_smoothing)
    MERGE_FIELD(foveated_elliptical_mask) MERGE_FIELD(foveated_nr) MERGE_FIELD(foveated_synthesis)
    MERGE_FIELD(diagnostics) MERGE_FIELD(status_json) MERGE_FIELD(benchmark_csv) MERGE_FIELD(benchmark_auto_pick) MERGE_FIELD(overlay_enabled) MERGE_FIELD(overlay_position) MERGE_FIELD(confine_cursor)
    MERGE_FIELD(menu_scale) MERGE_FIELD(menu_offset_x) MERGE_FIELD(menu_offset_y)
    MERGE_FIELD(luke_shared_swapchains)
#undef MERGE_FIELD
    if(base.advanced_mode!=desired.advanced_mode)current.advanced_mode=desired.advanced_mode;
    restore_preferences(current);
    return sanitize(current);
}

static bool request_changes(Channel& connection, const Settings& base, const Settings& desired) noexcept {
    try {
        const bool global=connection.global;
        const auto advanced=global?std::optional<bool>{}:global_advanced_mode(2000);
        if(!global && !advanced)return false;
        Lock lock(connection);
        if (!lock.acquired) return false;
        auto current=connection.data->snapshot.desired,prior=base,edited=desired;
        if(!global)current.advanced_mode=prior.advanced_mode=edited.advanced_mode=*advanced;
        auto merged = merge_changes(current, prior, edited);
        xrfg::select_luke_reconstruction_generator(merged, connection.data->snapshot.runtime);
        if (merged == connection.data->snapshot.desired) return true;
        if (!save(*connection.data,merged)) return false;
        if(benchmark_active(connection.data->snapshot.benchmark)) {
            auto& b=connection.data->snapshot.benchmark;b.phase=BenchmarkPhase::stopped;
            b.requested_ms=GetTickCount64();
            std::snprintf(b.message,sizeof(b.message),"Stopped by a manual settings change; your edit is kept.");
        }
        connection.data->snapshot.desired = merged;
        ++connection.data->snapshot.revision;
        return true;
    } catch (...) { return false; }
}

bool request_changes(const Settings& base, const Settings& desired) noexcept {
    try { return request_changes(channel(), base, desired); } catch (...) { return false; }
}

bool realvr_resolution_enabled(const wchar_t* executable) noexcept {
    try {
        auto& connection = profile_channel(game_configuration_path(executable));
        Lock lock(connection);
        if (lock.acquired && connection.data)
            return connection.data->snapshot.desired.realvr_match_headset_aspect;
        return load(game_configuration_path(executable)).realvr_match_headset_aspect;
    } catch (...) { return false; }
}

bool set_realvr_resolution_enabled(const wchar_t* executable, bool enabled) noexcept {
    try {
        auto& connection = profile_channel(game_configuration_path(executable));
        Settings base;
        {
            Lock lock(connection);
            if (!lock.acquired || !connection.data) return false;
            base = connection.data->snapshot.desired;
        }
        auto edited = base;
        edited.realvr_match_headset_aspect = enabled;
        return request_changes(connection, base, edited);
    } catch (...) { return false; }
}

namespace {
struct SuiteResult {
    Settings settings;BenchmarkSamples samples;BenchmarkMemory memory;
    std::string label,status;
    bool complete{};
    std::uint32_t eye_long_side{};
    bool vectors{},afw_success{};
};
struct SuiteRecorder {
    Channel* controller{};
    std::uint64_t run{}, revision{}, started{}, next_sample{};
    std::uint64_t fail_fast_since_ms{}, last_memory_request_ms{};
    const char* fail_fast_reason{};
    unsigned index{};
    unsigned dlssg_preset{};
    unsigned gpu_vendor{};
    bool has_osr_source{}, uevr_osr{};
    BenchmarkOptions options{};
    int rife_quality{18}; // immutable user quality captured when the suite starts
    std::ofstream stream;
    BenchmarkSamples samples;
    Settings settings;
    std::string label,game,runtime,aer_source;
    std::filesystem::path layout_path;
    std::vector<SuiteResult> results;
    std::vector<BenchmarkStep> plan;
    bool afw_success{};
    bool rife_success{};
    bool awaiting_runtime{};
    bool vector_success{};
    std::uint32_t eye_long_side{};
    bool memory_received{};
    BenchmarkMemory memory{};
};
SuiteRecorder& suite_recorder() { static SuiteRecorder value;return value; }
std::string quoted(std::string text) {
    std::string result="\"";
    for(char c:text) {if(c=='\"')result+='\"';result+=c;}
    return result+'\"';
}
std::string utf8_path(const std::filesystem::path& p) {
    const auto value=p.u8string();return {reinterpret_cast<const char*>(value.data()),value.size()};
}
std::filesystem::path benchmark_game_path(unsigned pid) {
    const auto handle=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,FALSE,pid);
    if(!handle)return {};
    std::vector<wchar_t> path(32768);DWORD size=static_cast<DWORD>(path.size());
    const bool found=QueryFullProcessImageNameW(handle,0,path.data(),&size)!=FALSE;
    CloseHandle(handle);return found ? std::filesystem::path(path.data()) : std::filesystem::path{};
}
bool suite_process_alive(unsigned pid) noexcept {
    const auto process=OpenProcess(SYNCHRONIZE,FALSE,pid);
    // Access denied does not prove exit. The heartbeat grace is still bounded.
    if(!process)return GetLastError()==ERROR_ACCESS_DENIED;
    const auto result=WaitForSingleObject(process,0);
    CloseHandle(process);
    return result==WAIT_TIMEOUT;
}
bool suite_runtime_fresh(const RuntimeStatus& r) {
    const auto now=GetTickCount64();
    return r.process_id && r.sessions && now>=r.heartbeat_ms && now-r.heartbeat_ms<5000;
}
bool suite_publish(Shared& shared,Settings desired,std::uint64_t now) {
    // Restoring a suite must not restore a stale global Advanced policy.
    desired.advanced_mode=shared.snapshot.desired.advanced_mode;
    desired=sanitize(desired);
    if(!save(shared,desired)) return false;
    auto& s=shared.snapshot;
    s.desired=desired;++s.revision;
    s.benchmark.revision=s.revision;
    s.benchmark.requested_ms=now;s.benchmark.started_ms=0;
    std::atomic_ref<std::uint64_t>(shared.benchmark_memory_request).store(0,std::memory_order_release);
    shared.benchmark_memory={};
    std::atomic_ref<std::uint64_t>(shared.benchmark_metrics_until_ms).store(GetTickCount64()+2000,std::memory_order_release);
    return true;
}
void suite_restore(Shared& shared,BenchmarkPhase phase,const char* message,std::uint64_t now) {
    auto desired=shared.benchmark_saved;
    xrfg::select_luke_reconstruction_generator(desired, shared.snapshot.runtime);
    const bool restored=suite_publish(shared,desired,now);
    auto& b=shared.snapshot.benchmark;
    b.phase=restored ? phase : BenchmarkPhase::error;
    std::atomic_ref<std::uint64_t>(shared.benchmark_metrics_until_ms).store(0,std::memory_order_release);
    std::snprintf(b.message,sizeof(b.message),"%s",restored ? message : "Could not restore the original settings; check the local profile.");
}
void csv_stat(std::ostream& stream,const std::vector<double>& values) {
    if(values.empty()) {stream<<"N/A,N/A,N/A";return;}
    stream<<*std::min_element(values.begin(),values.end())<<','<<benchmark_median(values)<<','<<*std::max_element(values.begin(),values.end());
}
void csv_mib(std::ostream& stream,bool valid,std::uint64_t bytes) {
    if(valid)stream<<double(bytes)/1048576.0;
    else stream<<"N/A";
}
bool same_trial(const Settings& a,const Settings& b) {
    return a.ofr_enabled==b.ofr_enabled && a.independent_pacing==b.independent_pacing &&
        a.enabled==b.enabled && a.frame_generation==b.frame_generation &&
        (a.frame_generation==3 ? a.hybrid_backend==b.hybrid_backend : a.backend==b.backend) &&
        (a.frame_generation!=4 || (a.rife_resolution==b.rife_resolution && a.rife_model==b.rife_model && a.rife_legacy==b.rife_legacy && a.rife_anti_shimmer==b.rife_anti_shimmer && a.rife_multiplier==b.rife_multiplier)) &&
        a.triple_frame_gen==b.triple_frame_gen && a.frame_multiplier==b.frame_multiplier &&
        a.auto_multiplier==b.auto_multiplier && a.auto_allow_1x==b.auto_allow_1x && a.auto_max_multiplier==b.auto_max_multiplier &&
        a.afw_mode==b.afw_mode && (!a.afw_mode || (a.luke_osr==b.luke_osr && (a.luke_osr!=2 || a.luke_osr_lower_quality==b.luke_osr_lower_quality)));
}
std::vector<BenchmarkScore> suite_scores(const SuiteRecorder& rec) {
    std::vector<BenchmarkScore> scores;
    scores.reserve(rec.results.size());
    for(const auto& result:rec.results) {
        const auto& settings=result.settings;
        // On NVIDIA, standalone FidelityFX is excluded from automatic winner
        // selection unless the user explicitly requested it. On Radeon it is the native flow engine.
        const bool exclude_fidelity=rec.gpu_vendor!=0x1002 && !rec.options.include_fidelityfx &&
            settings.enabled && settings.frame_generation==0 && settings.backend==0;
        auto score=benchmark_score(result.samples,result.complete && !exclude_fidelity);
        score.vectors=result.vectors;
        score.afw_only=!settings.enabled && settings.afw_mode!=0 && result.afw_success;
        score.rife=settings.enabled && settings.frame_generation==4;
        score.osr=settings.afw_mode!=0 && !settings.ofr_enabled && settings.luke_osr==2;
        score.osr_lower_quality=score.osr && settings.luke_osr_lower_quality;
        score.shading=settings.afw_shading_rate;
        score.eye_long_side=result.eye_long_side;
        // Consistently mark every 3X/4X route (including RIFE 3X/4X and AER 4X) as multi-frame.
        score.triple=settings.enabled && generation_multiplier(settings)>=3;
        score.display_hz=benchmark_median(result.samples.refresh_hz);
        scores.push_back(score);
    }
    return scores;
}
void suite_sync_results(Shared& shared,const SuiteRecorder& rec,std::optional<std::size_t> winner={}) {
    auto& out=shared.benchmark_results;
    out={};
    out.run_id=rec.run;
    const auto scores=suite_scores(rec);
    if(!winner && !scores.empty()) winner=benchmark_best(scores,rec.options.include_osr);
    out.winner_index=winner && *winner<kMaxBenchmarkResults ? static_cast<int>(*winner) : -1;
    const std::size_t n=std::min(rec.results.size(),kMaxBenchmarkResults);
    out.count=static_cast<std::uint32_t>(n);
    for(std::size_t i=0;i<n;++i) {
        const auto& r=rec.results[i];
        const auto& sc=scores[i];
        auto& e=out.entries[i];
        std::snprintf(e.label,sizeof(e.label),"%s",r.label.c_str());
        std::snprintf(e.status,sizeof(e.status),"%s",r.status.c_str());
        e.settings=r.settings;
        e.valid=sc.valid;
        e.winner=winner && *winner==i;
        e.cadence_valid=sc.cadence_valid;
        e.estimated=sc.mean_source==3;
        if(sc.valid) {
            e.fps_mean=sc.fps;
            if(!r.samples.fps.empty()) {
                const auto mm=std::minmax_element(r.samples.fps.begin(),r.samples.fps.end());
                e.fps_min=*mm.first;e.fps_max=*mm.second;
            }
            e.latency_ms=sc.latency;
            e.jitter_ms=sc.cadence_valid ? sc.frame_jitter_ms : -1.0;
            e.missed_slots=sc.cadence_valid ? sc.missed_slots : 0;
        }
        e.vram_mib=r.memory.vram_valid ? double(r.memory.vram_bytes)/1048576.0 : -1.0;
        e.gpu_usage_pct=r.samples.gpu_usage.empty() ? -1.0 : benchmark_mean(r.samples.gpu_usage);
        e.cpu_usage_pct=r.samples.cpu_usage.empty() ? -1.0 : benchmark_mean(r.samples.cpu_usage);
    }
}
void csv_layout(const SuiteRecorder& rec,const BenchmarkStatus& b) {
    if(rec.layout_path.empty())return;
    const auto steps=benchmark_export_plan(rec.options,rec.rife_quality,rec.gpu_vendor,rec.uevr_osr,rec.has_osr_source);
    std::ofstream output(rec.layout_path,std::ios::trunc);output.imbue(std::locale::classic());
    if(!output)throw std::runtime_error("Cannot write layout CSV");
    output<<"Game,Build,Metric";
    for(const auto& step:steps) output<<','<<quoted(step.label);
    output<<'\n'<<std::fixed<<std::setprecision(3);
    const char* metrics[]{
        "Output FPS min","Output FPS median","Output FPS max",
        "Cycle minimum min ms","Cycle minimum median ms","Cycle minimum max ms",
        "VRAM end MiB","RAM working set end MiB","RAM private commit end MiB","Shared GPU end MiB",
        "Output FPS mean","Cycle minimum mean ms","GPU usage mean %","CPU usage mean %"};
    for(unsigned metric=0;metric<14U;++metric) {
        output<<quoted(rec.game)<<','<<XRFG_IMPLEMENTATION_VERSION<<','<<metrics[metric];
        for(const auto& step:steps) {
            const auto wanted=benchmark_settings(rec.settings,step);
            const SuiteResult* result=nullptr;
            for(const auto& candidate:rec.results)if(same_trial(wanted,candidate.settings))result=&candidate;
            output<<',';
            if(!result){output<<"n.a.";continue;}
            if(metric==12){if(result->samples.gpu_usage.empty())output<<"N/A";else output<<benchmark_mean(result->samples.gpu_usage);continue;}
            if(metric==13){if(result->samples.cpu_usage.empty())output<<"N/A";else output<<benchmark_mean(result->samples.cpu_usage);continue;}
            if(metric>=10) {
                if(metric==10){const auto score=benchmark_score(result->samples,result->complete);if(score.valid)output<<score.fps;else output<<"N/A";}
                else if(result->samples.latency.empty())output<<"N/A";else output<<benchmark_mean(result->samples.latency);
                continue;
            }
            if(metric>=6) {
                const auto& m=result->memory;
                const bool valid=metric==6 ? m.vram_valid : metric==9 ? m.shared_gpu_valid : m.ram_valid;
                if(!valid)output<<"N/A";
                else output<<double(metric==6 ? m.vram_bytes : metric==7 ? m.ram_working_set_bytes : metric==8 ? m.ram_private_commit_bytes : m.shared_gpu_bytes)/1048576.0;
                continue;
            }
            const auto& values=metric<3 ? result->samples.fps : result->samples.latency;
            if(values.empty()){output<<"N/A";continue;}
            output<<(metric%3==0 ? *std::min_element(values.begin(),values.end()) : metric%3==1 ? benchmark_median(values) : *std::max_element(values.begin(),values.end()));
        }
        output<<'\n';
    }
    output.flush();if(!output)throw std::runtime_error("Layout CSV write failed");
}
void csv_finish(Shared& shared,SuiteRecorder& rec,const BenchmarkStatus& b,std::uint64_t ended,const char* verdict) {
    if(!rec.revision)return;
    const bool is_complete=std::string_view(verdict)=="complete";
    if(rec.stream.is_open()) {
        const auto& s=rec.settings;
        const auto measured=benchmark_score(rec.samples,is_complete);
        rec.stream<<XRFG_IMPLEMENTATION_VERSION<<','<<b.run_id<<','<<b.game_pid<<','<<quoted(rec.game)<<','<<rec.index+1<<','<<quoted(rec.label)<<','
            <<generation_multiplier(s)<<','<<(rec.options.mode==BenchmarkMode::aer?"AER":"Stereo")<<','<<quoted(rec.aer_source)<<','
            <<(s.afw_mode?s.luke_osr:0)<<','<<(s.afw_mode && s.luke_osr==2 ? int(s.luke_osr_lower_quality) : 0)<<','
            <<int(s.ofr_enabled)<<','<<(s.frame_generation==4 ? s.rife_model : 0)<<','
            <<int(s.nr_enabled)<<','<<int(s.foveated_enabled)<<','<<s.pacing_priority<<','
            <<(s.frame_generation!=2 ? "N/A" :
                rec.dlssg_preset==1 ? "A startup request" : rec.dlssg_preset==3 ? "C startup request" : "Game default / unverified")
            <<','<<double(kBenchmarkSettleMs)/1000.0<<','
            <<std::clamp((double(ended)-double(rec.started)-double(kBenchmarkSettleMs))/1000.0,
                0.0,double(kBenchmarkMeasureMs)/1000.0)<<',';
        csv_stat(rec.stream,rec.samples.fps);rec.stream<<',';
        if(measured.valid)rec.stream<<measured.fps;else rec.stream<<"N/A";
        rec.stream<<','<<rec.samples.fps.size()<<',';
        if(measured.valid) {
            const char* source=measured.mean_source==1?"output frame intervals":measured.mean_source==2?
                "accepted unique frame intervals":"sample-weighted estimate";
            rec.stream<<quoted(source)<<',';
            if(measured.mean_source!=3)rec.stream<<measured.counted_intervals<<','<<measured.observed_seconds;
            else rec.stream<<"N/A,N/A";
            rec.stream<<','<<measured.cadence_valid<<','<<measured.delivery_source<<',';
            if(measured.cadence_valid)rec.stream<<measured.frame_jitter_ms<<','<<measured.frame_p95_ms<<','
                <<measured.frame_p99_ms<<','<<measured.missed_slots<<','<<measured.late_percent;
            else rec.stream<<"N/A,N/A,N/A,N/A,N/A";
            rec.stream<<','<<measured.cadence_incomplete<<',';
        } else rec.stream<<"N/A,N/A,N/A,0,N/A,N/A,N/A,N/A,N/A,N/A,1,";
        csv_stat(rec.stream,rec.samples.latency);rec.stream<<',';
        if(rec.samples.latency.empty())rec.stream<<"N/A";else rec.stream<<benchmark_mean(rec.samples.latency);
        rec.stream<<','<<rec.samples.latency.size()<<',';
        if(rec.samples.gpu_usage.empty())rec.stream<<"N/A";else rec.stream<<benchmark_mean(rec.samples.gpu_usage);
        rec.stream<<',';
        if(rec.samples.cpu_usage.empty())rec.stream<<"N/A";else rec.stream<<benchmark_mean(rec.samples.cpu_usage);
        rec.stream<<','<<rec.memory.updated_ms<<',';
        csv_mib(rec.stream,rec.memory.vram_valid,rec.memory.vram_bytes);rec.stream<<',';
        csv_mib(rec.stream,rec.memory.shared_gpu_valid,rec.memory.shared_gpu_bytes);rec.stream<<',';
        csv_mib(rec.stream,rec.memory.ram_valid,rec.memory.ram_working_set_bytes);rec.stream<<',';
        csv_mib(rec.stream,rec.memory.ram_valid,rec.memory.ram_private_commit_bytes);rec.stream<<','
            <<rec.runtime<<','<<rec.eye_long_side<<',';
        if(rec.samples.refresh_hz.empty())rec.stream<<"N/A";else rec.stream<<benchmark_median(rec.samples.refresh_hz);
        rec.stream<<','<<int(rec.vector_success)<<','<<quoted(verdict)<<'\n';
        rec.stream.flush();
        if(!rec.stream)throw std::runtime_error("CSV write failed");
    }
    rec.results.push_back({rec.settings,rec.samples,rec.memory,rec.label,verdict,is_complete,rec.eye_long_side,rec.vector_success,rec.afw_success});
    suite_sync_results(shared,rec);
    csv_layout(rec,b);
    rec.revision=0;rec.samples={};
}
void csv_open(Shared& shared,SuiteRecorder& rec,BenchmarkStatus& b,unsigned preset,const RuntimeStatus& runtime,int rife_quality) {
    {auto* owner=rec.controller;rec=SuiteRecorder{};rec.controller=owner;}rec.run=b.run_id;
    rec.options=shared.benchmark_options;
    rec.has_osr_source=reconstruction_source(runtime);
    rec.uevr_osr=runtime.uevr_osr;
    rec.gpu_vendor=runtime.gpu_vendor ? runtime.gpu_vendor : xrfg::rendering_gpu_vendor();
    rec.runtime=runtime.vdxr_runtime?"VDXR":runtime.steamvr_runtime?"SteamVR":"Other";
    rec.aer_source=rec.options.mode==BenchmarkMode::stereo ? "Stereo"
        : runtime.luke_detected ? "LukeRoss"
        : runtime.uevr_osr ? "UEVR_AFR"
        : runtime.reframework_osr ? "REFramework_AFR"
        : "Manual_AER";
    rec.dlssg_preset=preset;
    rec.rife_quality=rife_quality;
    rec.plan=benchmark_execution_plan(rec.options,rife_quality,rec.gpu_vendor,rec.uevr_osr,rec.has_osr_source,
        runtime.rife_max_multiplier,runtime.dlssg_max_multiplier);
    b.count=static_cast<unsigned>(rec.plan.size());
    rec.game=utf8_path(benchmark_game_path(b.game_pid).filename());
    if(!b.csv)return;
    const auto folder=common_folder()/L"Benchmarks";
    std::filesystem::create_directories(folder);
    const auto stem=L"OFXR-V"+std::to_wstring(XRFG_IMPLEMENTATION_VERSION)+L"-"+std::to_wstring(b.run_id);
    rec.layout_path=folder/(stem+L".csv");
    const auto path=folder/(stem+L"-details.csv");
    rec.stream.open(path,std::ios::out|std::ios::trunc);
    rec.stream.imbue(std::locale::classic());rec.stream<<std::fixed<<std::setprecision(3);
    if(!rec.stream)throw std::runtime_error("Cannot create benchmark CSV");
    rec.stream<<"Build,Run,GamePID,Game,Step,Route,Multiplier,Mode,AERSource,OSRMode,OSRFaster,AERFramegen,RIFEModel,Neural,FoveatedDLSS,PacingPriority,DLSSGPreset,SettleSeconds,UsefulSeconds,OutputFPSMin,OutputFPSMedian,OutputFPSMax,OutputFPSMean,FPSSamples,FPSMeanSource,MeanFrameIntervals,MeanObservedSeconds,CadenceValid,CadenceSource,FrameIntervalStdDevMs,FrameIntervalP95Ms,FrameIntervalP99Ms,EstimatedMissedSlots,LongIntervalPercent,CadenceIncomplete,CycleMinimumMinMs,CycleMinimumMedianMs,CycleMinimumMaxMs,CycleMinimumMeanMs,CycleSamples,GPUUsageMeanPct,CPUUsageMeanPct,MemorySnapshotMs,VRAMEndMiB,SharedGPUEndMiB,RAMWorkingSetEndMiB,RAMPrivateCommitEndMiB,Runtime,EyeLongSide,DisplayHz,NativeVectors,Status\n";
    rec.stream.flush();if(!rec.stream)throw std::runtime_error("Cannot write benchmark CSV header");
    std::snprintf(b.csv_path,sizeof(b.csv_path),"%s",utf8_path(rec.layout_path).c_str());
}
void suite_complete(Shared& shared,const SuiteRecorder& rec,std::uint64_t now) {
    auto& b=shared.snapshot.benchmark;
    const auto scores=suite_scores(rec);
    const auto best=benchmark_best(scores,rec.options.include_osr);
    suite_sync_results(shared,rec,best);
    if(!b.auto_pick) {
        suite_restore(shared,BenchmarkPhase::complete,"Complete. Original settings restored.",now);return;
    }
    if(!best) {
        suite_restore(shared,BenchmarkPhase::complete,"Complete. No valid automatic choice; original settings restored.",now);return;
    }
    const auto& result=rec.results[*best];const auto& score=scores[*best];
    auto selected=result.settings;
    // OSR-only trials run through the ordinary bridge to keep the matrix live.
    // Only an OSR-only winner on an attached Luke Ross / UEVR AFR source arms
    // the direct reconstruction-only startup path; Stereo never requests it.
    selected.afw_only = rec.has_osr_source && score.afw_only;
    const bool restart_afw_only = rec.has_osr_source && selected.afw_only &&
        shared.snapshot.runtime.pacing_mode != kAfwOnlyPacingMode;
    if(!suite_publish(shared,selected,now)) {
        suite_restore(shared,BenchmarkPhase::error,"Could not save automatic choice; original settings restored.",now);return;
    }
    b.phase=BenchmarkPhase::complete;
    std::atomic_ref<std::uint64_t>(shared.benchmark_metrics_until_ms).store(0,std::memory_order_release);
    auto label=result.label;
    const auto fps=std::minmax_element(result.samples.fps.begin(),result.samples.fps.end());
    const auto latency=std::minmax_element(result.samples.latency.begin(),result.samples.latency.end());
    std::snprintf(b.message,sizeof(b.message),"Complete. Selected %s: %.2f mean FPS%s (%.1f-%.1f), %.1f ms (%.1f-%.1f).%s",
        label.c_str(),score.fps,score.mean_source==3?" est.":"",*fps.first,*fps.second,score.latency,*latency.first,*latency.second,
        restart_afw_only ? " Restart the game to activate Frame Reconstruction only." : "");
}
void suite_prune_remaining(SuiteRecorder& rec,std::size_t from,auto predicate) {
    if(from>=rec.plan.size())return;
    rec.plan.erase(std::remove_if(rec.plan.begin()+from,rec.plan.end(),predicate),rec.plan.end());
}
void suite_advance(Shared& shared,SuiteRecorder& rec,std::uint64_t now) {
    auto& b=shared.snapshot.benchmark;
    benchmark_limit_independent(rec.plan,b.index+1,shared.snapshot.runtime.rife_max_multiplier,
        shared.snapshot.runtime.dlssg_max_multiplier,rec.options.mode==BenchmarkMode::aer);
    if(rec.options.stop_at_refresh) {
        const auto scores=suite_scores(rec);
        benchmark_prune_if_at_refresh(rec.plan,b.index+1,scores);
    }
    b.count=static_cast<unsigned>(rec.plan.size());
    if(++b.index>=rec.plan.size()) {
        suite_complete(shared,rec,now);rec.stream.close();return;
    }
    b.phase=BenchmarkPhase::applying;
    std::snprintf(b.label,sizeof(b.label),"%s",rec.plan[b.index].label.c_str());
    if(!suite_publish(shared,benchmark_settings(shared.benchmark_saved,rec.plan[b.index]),now))
        suite_restore(shared,BenchmarkPhase::error,"Could not apply the next test; stopped.",now);
}

} // namespace

BenchmarkResultsSnapshot benchmark_results() noexcept {
    try {
        auto& c=channel();Lock lock(c);if(!lock.acquired || !c.data)return {};
        return c.data->benchmark_results;
    } catch(...) {return {};}
}
bool apply_benchmark_result(std::size_t index) noexcept {
    try {
        Settings chosen{};
        {
            auto& c=channel();Lock lock(c,2000);if(!lock.acquired || !c.data)return false;
            if(benchmark_active(c.data->snapshot.benchmark))return false;
            const auto& r=c.data->benchmark_results;
            if(index>=r.count || index>=kMaxBenchmarkResults || !r.entries[index].valid)return false;
            chosen=r.entries[index].settings;
        }
        return request(chosen);
    } catch(...) {return false;}
}

bool start_benchmark(const BenchmarkOptions& requested_options) noexcept {
    if (!benchmark_enabled()) return false;
    try {
        auto& c=channel();Lock lock(c,2000);if(!lock.acquired)return false;
        auto& shared=*c.data;auto& s=shared.snapshot;auto& b=s.benchmark;
        if(benchmark_active(b))return false;
        if(!suite_runtime_fresh(s.runtime)) {
            b={};b.phase=BenchmarkPhase::error;
            std::snprintf(b.message,sizeof(b.message),"Open the game and load the test scene first.");return false;
        }
        if(s.runtime.pacing_mode==kAfwOnlyPacingMode || s.runtime.afw_only_session) {
            b={};b.phase=BenchmarkPhase::error;
            std::snprintf(b.message,sizeof(b.message),"Frame Reconstruction only is active. Disable it in the Reconstruction tab and restart the game to run tests.");return false;
        }
        if((s.runtime.pacing_mode==kIndependentPacingMode)!=s.desired.independent_pacing) {
            b={};b.phase=BenchmarkPhase::error;
            std::snprintf(b.message,sizeof(b.message),"Restart the game to apply the selected delivery route before benchmarking.");return false;
        }
        if(s.runtime.pacing_mode!=kIndependentPacingMode) {
            b={};b.phase=BenchmarkPhase::error;
            std::snprintf(b.message,sizeof(b.message),"Benchmarks require Independent pacing. Select it and restart the game.");return false;
        }
        const bool has_osr=reconstruction_source(s.runtime);
        if(requested_options.include_osr && !has_osr) {
            b={};b.phase=BenchmarkPhase::error;
            std::snprintf(b.message,sizeof(b.message),"No compatible Luke Ross or UEVR AFR source detected for OSR tests.");return false;
        }
        BenchmarkOptions opts=requested_options;
        if(opts.mode!=BenchmarkMode::aer)opts.include_osr=false;
        const unsigned vendor=s.runtime.gpu_vendor ? s.runtime.gpu_vendor : xrfg::rendering_gpu_vendor();
        auto plan=benchmark_execution_plan(opts,s.desired.rife_resolution,vendor,s.runtime.uevr_osr,has_osr,
            s.runtime.rife_max_multiplier,s.runtime.dlssg_max_multiplier);
        if(plan.empty()) {
            b={};b.phase=BenchmarkPhase::error;
            std::snprintf(b.message,sizeof(b.message),"Select at least one test route.");return false;
        }
        shared.benchmark_saved=s.desired;
        shared.benchmark_options=opts;
        shared.benchmark_results={};
        const auto now=GetTickCount64();
        const auto run=std::max(b.run_id+1,(now<<16)^GetCurrentProcessId());
        b={};
        b.full=opts.include_hybrid||opts.include_dlssg||opts.include_fsr;
        b.luke=opts.include_osr;
        b.mode=opts.mode;
        b.stop_at_refresh=opts.stop_at_refresh;
        b.advanced=s.desired.advanced_mode;
        b.auto_pick=s.desired.benchmark_auto_pick;
        b.csv=s.desired.benchmark_csv;
        b.game_pid=s.runtime.process_id;
        b.run_id=run;
        b.count=static_cast<unsigned>(plan.size());
        b.phase=BenchmarkPhase::applying;
        std::snprintf(b.label,sizeof(b.label),"%s",plan[0].label.c_str());
        if(!suite_publish(shared,benchmark_settings(shared.benchmark_saved,plan[0]),now)) {
            b.phase=BenchmarkPhase::error;std::snprintf(b.message,sizeof(b.message),"Could not save the first test settings.");return false;
        }
        suite_recorder().controller=&c;
        return true;
    } catch(...) {return false;}
}
bool start_benchmark(bool full,bool aer_osr) noexcept {
    if (!benchmark_enabled()) return false;
    try {
        bool aer=false;
        {
            auto& c=channel();Lock lock(c,2000);if(!lock.acquired || !c.data)return false;
            aer=c.data->snapshot.desired.ofr_enabled;
        }
        const auto opts=aer_osr ? benchmark_preset_aer_osr(true,true)
            : (full ? benchmark_preset_complete(aer) : benchmark_preset_optical(aer));
        return start_benchmark(opts);
    } catch(...) {return false;}
}
void stop_benchmark() noexcept {
    try {
        auto& rec=suite_recorder();auto& c=rec.controller?*rec.controller:channel();Lock lock(c,2000);if(!lock.acquired)return;
        if(benchmark_active(c.data->snapshot.benchmark))
            suite_restore(*c.data,BenchmarkPhase::stopped,"Stopped. Original settings restored.",GetTickCount64());
    } catch(...) {}
}
void tick_benchmark(std::uint64_t now) noexcept {
    try {
        const bool permitted=benchmark_enabled();
        auto& rec=suite_recorder();auto& c=rec.controller?*rec.controller:channel();Lock lock(c);if(!lock.acquired)return;
        if(!now)now=GetTickCount64();
        auto& shared=*c.data;auto& s=shared.snapshot;auto& b=s.benchmark;
        const auto own_pid=GetCurrentProcessId();
        if (!permitted && benchmark_active(b))
            suite_restore(shared,BenchmarkPhase::stopped,"Advanced mode disabled; original settings restored.",now);
        if(!benchmark_active(b)) {
            std::atomic_ref<std::uint64_t>(shared.benchmark_memory_request).store(0,std::memory_order_release);
            std::atomic_ref<std::uint64_t>(shared.benchmark_metrics_until_ms).store(0,std::memory_order_release);
            if(rec.run==b.run_id && b.controller_pid==own_pid) {
                csv_finish(shared,rec,b,b.requested_ms,b.phase==BenchmarkPhase::complete ? "complete" : "stopped / partial");
                rec.stream.close();
            }
            rec.controller=nullptr;
            return;
        }
        if(b.controller_pid && b.controller_pid!=own_pid)return;
        b.controller_pid=own_pid;rec.controller=&c;
        std::atomic_ref<std::uint64_t>(shared.benchmark_metrics_until_ms).store(GetTickCount64()+2000,std::memory_order_release);
        try {
            if(rec.run!=b.run_id)csv_open(shared,rec,b,s.runtime.dlssg_preset_request,s.runtime,shared.benchmark_saved.rife_resolution);
            if(s.runtime.process_id!=b.game_pid || !s.runtime.sessions || !suite_runtime_fresh(s.runtime)) {
                const auto wall_now=GetTickCount64();
                const bool alive=s.runtime.process_id==b.game_pid && s.runtime.sessions && suite_process_alive(b.game_pid);
                if(alive && benchmark_reconfiguration_grace(s.runtime,wall_now,s.desired.frame_generation==4)) {
                    // Initialization can block frame/status publication. Do not
                    // turn a live worker startup into a game-disconnect error,
                    // and never retain any measurements across that gap.
                    rec.awaiting_runtime=true;
                    b.phase=BenchmarkPhase::applying;b.started_ms=0;
                    std::atomic_ref<std::uint64_t>(shared.benchmark_memory_request).store(0,std::memory_order_release);
                    shared.benchmark_memory={};rec.revision=0;rec.samples={};rec.memory={};
                    rec.fail_fast_since_ms=0;rec.fail_fast_reason=nullptr;
                    std::snprintf(b.message,sizeof(b.message),"Waiting for game frame updates; the current test will restart.");
                    return;
                }
                csv_finish(shared,rec,b,now,alive?"frame updates timed out / partial":"game disconnected / partial");
                suite_restore(shared,BenchmarkPhase::error,alive?
                    "Game process is alive but frame updates timed out. Original settings restored.":
                    "Game disconnected. Original settings restored.",now);rec.stream.close();return;
            }
            if(rec.awaiting_runtime) {
                rec.awaiting_runtime=false;b.requested_ms=now;
                std::snprintf(b.message,sizeof(b.message),"Frame updates resumed; restarting the current test.");
            }
            if(s.revision!=b.revision) {
                b.phase=BenchmarkPhase::stopped;
                std::snprintf(b.message,sizeof(b.message),"Settings changed outside the suite; stopped.");return;
            }
            const auto skip_rife_and_advance=[&](const char* reason) {
                rec.revision=b.revision;rec.index=b.index;rec.started=now;rec.settings=s.desired;
                rec.label=b.label;rec.samples={};rec.memory={};rec.vector_success=false;rec.afw_success=false;
                ++b.skipped;
                csv_finish(shared,rec,b,now,reason);
                suite_prune_remaining(rec,b.index+1,[](const auto& step){return step.generation==4;});
                suite_advance(shared,rec,now);
            };
            if(b.phase==BenchmarkPhase::applying) {
                const bool quality_pending=(b.luke || reconstruction_source(s.runtime) || s.runtime.afw_running) &&
                    !(s.desired.ofr_enabled && s.desired.enabled) && s.desired.afw_mode &&
                    ((s.runtime.osr_mode>=0 && s.runtime.osr_mode!=s.desired.luke_osr) ||
                     (s.desired.luke_osr==2 && s.runtime.osr_lower_quality>=0 && s.runtime.osr_lower_quality!=int(s.desired.luke_osr_lower_quality)));
                const bool rife=s.desired.frame_generation==4;
                if(rife && s.runtime.rife_error) {
                    const char* reason=s.runtime.rife_error==1 ? "skipped: RIFE timeout"
                        : s.runtime.rife_error==2 ? "skipped: RIFE unavailable"
                        : "skipped: RIFE optimization failed";
                    skip_rife_and_advance(reason);
                    return;
                }
                const bool optimizing=rife && s.runtime.rife_optimizing;
                if(optimizing){b.requested_ms=now;return;} // wait until completion, Stop/disconnect remain available
                const bool rife_pending=rife && (!s.runtime.rife_execution_active || !(s.runtime.rife_tensorrt||s.runtime.rife_vulkan||s.runtime.rife_airframe_active) ||
                    s.runtime.generation_state!=GenerationState::ready);
                if(s.runtime.applied_revision!=b.revision || s.runtime.pending || quality_pending || rife_pending) {
                    if(rife_pending)std::snprintf(b.message,sizeof(b.message),"Waiting for RIFE setup and optimized output.");
                    if(now>=b.requested_ms+(rife?65000:30000)) {
                        if(!rife)suite_restore(shared,BenchmarkPhase::error,"Settings not applied within 30 seconds; stopped.",now);
                        else skip_rife_and_advance("RIFE setup unavailable / skipped");
                    }
                    return;
                }
                b.phase=BenchmarkPhase::running;b.started_ms=now;
                rec.revision=b.revision;rec.index=b.index;rec.started=now;
                rec.settings=s.desired;rec.label=b.label;rec.samples={};
                rec.afw_success=false;rec.rife_success=false;rec.vector_success=false;rec.eye_long_side=0;
                rec.memory_received=false;rec.last_memory_request_ms=0;rec.memory={};
                rec.fail_fast_since_ms=0;rec.fail_fast_reason=nullptr;
                rec.next_sample=now;
            }
            if(s.desired.frame_generation==4 && s.runtime.rife_error) {
                const char* reason=s.runtime.rife_error==1 ? "skipped: RIFE timeout"
                    : s.runtime.rife_error==2 ? "skipped: RIFE unavailable"
                    : "skipped: RIFE optimization failed";
                skip_rife_and_advance(reason);
                return;
            }
            if(s.desired.frame_generation==4 && s.runtime.rife_optimizing) {
                // Optimization started after the first inference. Discard warm-up
                // samples and begin a fresh measured interval after compilation.
                b.phase=BenchmarkPhase::applying;b.requested_ms=now;b.started_ms=0;
                std::atomic_ref<std::uint64_t>(shared.benchmark_memory_request).store(0,std::memory_order_release);
                shared.benchmark_memory={};rec.revision=0;rec.samples={};rec.memory={};
                rec.fail_fast_since_ms=0;rec.fail_fast_reason=nullptr;return;
            }
            if(now>=rec.next_sample) {
                rec.next_sample=now+100;
                if(s.runtime.applied_revision==b.revision && s.runtime.telemetry.updated_ms<=GetTickCount64()) {
                    const auto previous=rec.samples.last_ms;
                    rec.samples.observe(s.runtime.telemetry,b.started_ms,std::min(now+1,b.started_ms+kBenchmarkDurationMs));
                    if(rec.samples.last_ms!=previous) {
                        if(const auto side=s.runtime.eye_long_side)rec.eye_long_side=rec.eye_long_side?std::min(rec.eye_long_side,side):side;
                        rec.vector_success |= s.desired.enabled && s.desired.frame_generation!=4 && s.runtime.telemetry.generating && s.runtime.motion_source==1 &&
                            (s.runtime.generation_state==GenerationState::ready || s.runtime.generation_state==GenerationState::multi_frame_unsupported);
                    }
                    if(now>=b.started_ms+kBenchmarkSettleMs)
                        rec.samples.observe_utilization(s.runtime.gpu_usage,s.runtime.cpu_usage,GetTickCount64());
                }
                rec.afw_success |= s.runtime.afw_running;
                rec.rife_success |= s.runtime.rife_execution_active && s.runtime.telemetry.generating;

                // Fail-fast: if a route stays in a terminal unavailable/missing-guide state
                // for 2s after the settle window, skip immediately instead of waiting out 10s.
                if(now>=b.started_ms+kBenchmarkSettleMs && s.runtime.applied_revision==b.revision) {
                    const char* terminal=benchmark_terminal_failure_reason(s.desired,s.runtime,rec.samples.generated,rec.vector_success);
                    if(terminal) {
                        if(!rec.fail_fast_since_ms) { rec.fail_fast_since_ms=now; rec.fail_fast_reason=terminal; }
                        else if(now>=rec.fail_fast_since_ms+kBenchmarkFailFastMs) {
                            ++b.skipped;
                            const auto failed_gen=s.desired.frame_generation;
                            const auto failed_state=s.runtime.generation_state;
                            const int failed_mult=generation_multiplier(s.desired);
                            csv_finish(shared,rec,b,now,rec.fail_fast_reason);
                            if(failed_gen==2 && (failed_state==GenerationState::unavailable || failed_state==GenerationState::initialization_failed))
                                suite_prune_remaining(rec,b.index+1,[](const auto& step){return step.generation==2;});
                            else if(failed_gen==2 && failed_state==GenerationState::multi_frame_unsupported && failed_mult>=3)
                                suite_prune_remaining(rec,b.index+1,[](const auto& step){return step.generation==2 && !step.aer && step.multiplier>=3;});
                            else if(failed_gen==1 && failed_state==GenerationState::runtime_missing)
                                suite_prune_remaining(rec,b.index+1,[](const auto& step){return step.generation==1;});
                            suite_advance(shared,rec,now);
                            return;
                        }
                    } else {
                        rec.fail_fast_since_ms=0;
                        rec.fail_fast_reason=nullptr;
                    }
                }
            }
            if(shared.benchmark_memory.revision==b.revision && shared.benchmark_memory.updated_ms>=rec.started) {
                rec.memory=shared.benchmark_memory;
                rec.memory_received=true;
            }
            if(!rec.memory_received && now>=b.started_ms+kBenchmarkMemoryRequestMs &&
               (!rec.last_memory_request_ms || now>=rec.last_memory_request_ms+500)) {
                shared.benchmark_memory={};
                std::atomic_ref<std::uint64_t>(shared.benchmark_memory_request).store(b.revision,std::memory_order_release);
                rec.last_memory_request_ms=now;
            }
            if(now<b.started_ms+kBenchmarkDurationMs)return;
            csv_finish(shared,rec,b,now,
                s.desired.frame_generation==4 && !rec.rife_success ? "no confirmed RIFE output"
                : b.luke && s.desired.afw_mode && !rec.afw_success ? "no confirmed OSR output"
                : rec.samples.fps.empty() ? "no measured presentation rate"
                : s.desired.enabled && !rec.samples.generated ? "no confirmed generation"
                : benchmark_requires_game_vectors(s.desired) && !rec.vector_success ? "no confirmed game-vector generation"
                : "complete");
            suite_advance(shared,rec,now);
        } catch(...) {
            rec.stream.close();suite_restore(shared,BenchmarkPhase::error,"CSV output failed; suite stopped. Check the Benchmarks folder.",now);
        }
    } catch(...) {}
}

std::uint64_t take_benchmark_memory_request() noexcept {
    try {
        auto& c=channel();
        auto* view=c.view();
        if(!view || !std::atomic_ref<std::uint64_t>(view->benchmark_memory_request).load(std::memory_order_acquire))return 0;
        Lock lock(c);if(!lock.acquired)return 0;
        const auto& b=c.data->snapshot.benchmark;
        if(!benchmark_active(b) || b.game_pid!=GetCurrentProcessId())return 0;
        return std::atomic_ref<std::uint64_t>(c.data->benchmark_memory_request).exchange(0,std::memory_order_acq_rel);
    } catch(...) {return 0;}
}
void report_benchmark_memory(BenchmarkMemory memory) noexcept {
    try {
        auto& c=channel();Lock lock(c);if(!lock.acquired)return;
        const auto& b=c.data->snapshot.benchmark;
        if(benchmark_active(b) && b.game_pid==GetCurrentProcessId() && memory.revision==b.revision)
            c.data->benchmark_memory=memory;
    } catch(...) {}
}

void report_runtime(RuntimeStatus status) noexcept {
    status.gpu_vendor=xrfg::rendering_gpu_vendor();
    try {
        auto& connection = channel();
        Lock lock(connection);
        if (!lock.acquired) return;
#ifdef _WIN32
        status.process_id = GetCurrentProcessId();
        status.heartbeat_ms = GetTickCount64();
#endif
        status.overlay_limit_mask=overlay_limits.load(std::memory_order_relaxed);
        status.message[sizeof(status.message) - 1] = '\0';
        if (connection.data->snapshot.runtime.process_id == status.process_id) {
            status.telemetry = connection.data->snapshot.runtime.telemetry;
            status.video_memory = connection.data->snapshot.runtime.video_memory;
            status.gpu_usage = connection.data->snapshot.runtime.gpu_usage;
            status.cpu_usage = connection.data->snapshot.runtime.cpu_usage;
        }
        auto& snapshot = connection.data->snapshot;
        snapshot.runtime = status;
        // An older profile may already have this combination when Luke attaches.
        if (!benchmark_active(snapshot.benchmark) &&
            xrfg::select_luke_reconstruction_generator(snapshot.desired, status))
            ++snapshot.revision;
#ifdef _WIN32
        discovery().report(status);
#endif
    } catch (...) {}
}
void report_video_memory(VideoMemoryStatus value) noexcept {
    try {
        auto& c=channel(); Lock lock(c); if(!lock.acquired)return;
        auto& runtime=c.data->snapshot.runtime;
        if(runtime.process_id && runtime.process_id!=GetCurrentProcessId())return;
        runtime.video_memory=value;
    } catch(...) {}
}
void report_gpu_usage(GpuUsageStatus value) noexcept {
    try {
        auto& c=channel();Lock lock(c);if(!lock.acquired)return;
        auto& runtime=c.data->snapshot.runtime;
        if(runtime.process_id && runtime.process_id!=GetCurrentProcessId())return;
        runtime.gpu_usage=value;
    }catch(...){}
}
void report_cpu_usage(CpuUsageStatus value) noexcept {
    try {
        auto& c=channel();Lock lock(c);if(!lock.acquired)return;
        auto& runtime=c.data->snapshot.runtime;
        if(runtime.process_id && runtime.process_id!=GetCurrentProcessId())return;
        runtime.cpu_usage=value;
    }catch(...){}
}
std::string interface_cpu_text(const Snapshot& value,std::uint64_t now) {
    const auto& cpu=value.runtime.cpu_usage;
    if(!value.connected || !cpu.valid || !cpu.updated_ms || now<cpu.updated_ms || now-cpu.updated_ms>=3000 ||
       !std::isfinite(cpu.percent) || cpu.percent<0 || cpu.percent>100)return "CPU N/A";
    char text[32]{};std::snprintf(text,sizeof(text),"CPU %.0f%%",cpu.percent);return text;
}
std::string interface_gpu_text(const Snapshot& value,std::uint64_t now) {
    const auto& gpu=value.runtime.gpu_usage;
    if(!value.connected || !gpu.valid || !gpu.updated_ms || now<gpu.updated_ms || now-gpu.updated_ms>=3000 ||
       !std::isfinite(gpu.percent) || gpu.percent<0 || gpu.percent>100)return "GPU N/A";
    char text[32]{};std::snprintf(text,sizeof(text),"GPU %.0f%%",gpu.percent);return text;
}
std::string interface_vram_text(const Snapshot& value) {
    const auto& memory=value.runtime.video_memory;
    if(!value.connected || !memory.updated_ms || !memory.budget_bytes || (memory.rife_active && !memory.rife_valid))return "VRAM N/A";
    char text[48]{};
    std::snprintf(text,sizeof(text),"VRAM %.0f%%",100.*double(memory.used_bytes)/double(memory.budget_bytes));
    return text;
}
std::string interface_resolution_text(const Snapshot& value) {
    const auto& r=value.runtime;
    if(!value.connected || !r.eye_width || !r.eye_height)return {};
    char text[48]{};
    std::snprintf(text,sizeof(text),"%ux%u / eye",r.eye_width,r.eye_height);
    return text;
}
void report_overlay_limit(OverlaySwapchain surface, bool refused) noexcept {
    const auto bit=static_cast<unsigned>(surface);
    if(refused) overlay_limits.fetch_or(bit,std::memory_order_relaxed);
    else overlay_limits.fetch_and(~bit,std::memory_order_relaxed);
    try {
        auto& connection=channel();Lock lock(connection);
        if(!lock.acquired)return;
        auto& runtime=connection.data->snapshot.runtime;
#ifdef _WIN32
        if(runtime.process_id && runtime.process_id!=GetCurrentProcessId())return;
#endif
        runtime.overlay_limit_mask=overlay_limits.load(std::memory_order_relaxed);
    } catch(...) {}
}
void set_interface_visible(InterfaceSurface surface, bool visible) noexcept {
    try {
        auto& c = channel(); auto* view = c.view(); if (!view) return;
        const auto index = static_cast<unsigned>(surface); if (index > 3) return;
        std::atomic_ref<std::uint64_t>(view->visible_until_ms[index]).store(
            visible ? GetTickCount64() + 1000 : 0, std::memory_order_release);
    } catch (...) {}
}
bool interface_telemetry_requested() noexcept {
    try {
        auto& c = channel(); auto* view = c.view(); if (!view) return false;
        // CSV samples need the same metrics with F9 and both menus off.
        const auto now = GetTickCount64();
        if(std::atomic_ref<std::uint64_t>(view->benchmark_metrics_until_ms).load(std::memory_order_acquire)>now)return true;
        for (auto& deadline : view->visible_until_ms)
            if (std::atomic_ref<std::uint64_t>(deadline).load(std::memory_order_acquire) > now) return true;
    } catch (...) {}
    return false;
}
void report_interface_telemetry(InterfaceTelemetry value) noexcept {
    try {
        auto& c = channel(); Lock lock(c); if (!lock.acquired) return;
        if (c.data->snapshot.runtime.process_id && c.data->snapshot.runtime.process_id != GetCurrentProcessId()) return;
        value.updated_ms = GetTickCount64(); c.data->snapshot.runtime.telemetry = value;
    } catch (...) {}
}
std::string_view interface_vectors_text(const Snapshot& s, std::uint64_t now) noexcept {
    const auto& r = s.runtime;
    // Native SR/RR is the only typed vector ingress in V456. FSR FG is a
    // consumer, never evidence of FSR-origin vectors.
    return s.connected && r.upscaler_evaluations && r.upscaler_motion &&
        now >= r.upscaler_last_seen_ms && now - r.upscaler_last_seen_ms < 2000 ? "DLSS" : "None";
}
bool interface_aer_active(const Snapshot& s,std::uint64_t now) noexcept {
    const auto& r=s.runtime;const auto& e=r.ofr_evidence;
    return s.connected && s.desired.enabled && s.desired.ofr_enabled && r.generation_state!=GenerationState::paused && !r.pending &&
        r.applied_revision==s.revision && r.heartbeat_ms && now>=r.heartbeat_ms && now-r.heartbeat_ms<2000 &&
        e.outputs && e.last_output_ms && now>=e.last_output_ms && now-e.last_output_ms<1000 &&
        e.last_output_ms>=e.last_bypass_ms;
}
std::string interface_aer_text(const Snapshot& s,std::uint64_t now) {
    if(!s.desired.ofr_enabled)return "AER: Off";
    if(!s.desired.enabled)return "AER: Inactive (framegen off)";
    if(!s.connected)return "AER: Waiting for game";
    const auto& r=s.runtime;const auto& e=r.ofr_evidence;
    if(r.pending || r.applied_revision!=s.revision)return "AER: Applying settings";
    if(r.generation_state==GenerationState::paused)return "AER: Paused";
    const bool live=r.heartbeat_ms && now>=r.heartbeat_ms && now-r.heartbeat_ms<2000;
    const char* state=interface_aer_active(s,now)?"ACTIVE":!live?"NO LIVE PROOF":
        e.last_bypass_ms && e.last_bypass_ms>=e.last_output_ms?"BYPASS":"NO CONFIRMED OUTPUT";
    char text[128]{};
    std::snprintf(text,sizeof(text),"AER: %s | Out %llu | Byp %llu | ? %llu",state,
        static_cast<unsigned long long>(e.outputs),static_cast<unsigned long long>(e.bypasses),
        static_cast<unsigned long long>(e.unknown));
    return text;
}
std::string_view interface_aer_source_text(const Snapshot& s) noexcept {
    if(!s.desired.ofr_enabled || !s.desired.enabled)return {};
    return s.runtime.ofr_delivery==1?"Input: alternating releases":
        s.runtime.ofr_delivery==2?"Input: paired releases; AER phase assumed":
        "Input: waiting for release cadence";
}
std::string_view interface_eye_identity_text(const Snapshot& s, std::uint64_t now) noexcept {
    const auto& m = s.runtime.telemetry;
    if (!s.connected || !m.updated_ms || now < m.updated_ms || now - m.updated_ms >= 2000) return {};
    switch (m.eye_identity_source) {
    case EyeIdentitySource::metadata: return "Frame identity: Metadata";
    case EyeIdentitySource::pixel_markers: return "Frame identity: Pixel markers";
    case EyeIdentitySource::both: return "Frame identity: Metadata + pixel markers";
    default: return {};
    }
}
std::string_view interface_state_text(const Snapshot& s) noexcept {
    if (!s.connected) return "Waiting";
    const auto& r = s.runtime;
    if(interface_afw_only_active(s,GetTickCount64())) {
        const bool nr=s.desired.nr_enabled && r.nr_running;
        if(normalize_osr_reconstruction(s.desired.luke_osr)==2) return nr ? "OSR + Neural" : "OSR";
        return nr ? "AFW + Neural" : "AFW";
    }
    if (!s.desired.enabled && s.desired.foveated_enabled &&
        r.heartbeat_ms && GetTickCount64() >= r.heartbeat_ms &&
        GetTickCount64() - r.heartbeat_ms < 2000 &&
        r.foveated_active && !r.foveated_fallback) {
        const bool nr = s.desired.nr_enabled && r.nr_running;
        return nr ? "Foveated + Neural" : "Foveated DLSS";
    }
    if (r.generation_state == GenerationState::paused) return "Paused";
    if (r.pending || r.applied_revision != s.revision) return "Applying settings";
    if(s.desired.enabled && s.desired.frame_generation==4 && r.rife_error)
        return "RIFE optimization error";
    if(s.desired.enabled && s.desired.frame_generation==4 && r.rife_optimizing)
        return "Optimizing, please wait";
    if(s.desired.enabled && s.desired.ofr_enabled) {
        const bool active=interface_aer_active(s,GetTickCount64());
        const int mode=active?r.generation_mode:s.desired.frame_generation;
        const int route=mode==1?5:mode==2?6:mode==4?7:mode==3?4:std::clamp(s.desired.backend,0,3);
        // Static labels retain the actual generator and AER output evidence,
        // including waiting/bypass/error; enabling AER alone never turns green.
        static constexpr std::string_view names[8][5]={
            {"AER FidelityFX", "AER FidelityFX + Neural", "AER FidelityFX: Error", "AER FidelityFX: Bypass", "AER FidelityFX: Waiting"},
            {"AER Nvidia OFA", "AER Nvidia OFA + Neural", "AER Nvidia OFA: Error", "AER Nvidia OFA: Bypass", "AER Nvidia OFA: Waiting"},
            {"AER Nvidia OFA", "AER Nvidia OFA + Neural", "AER Nvidia OFA: Error", "AER Nvidia OFA: Bypass", "AER Nvidia OFA: Waiting"},
            {"AER Nvidia OFA", "AER Nvidia OFA + Neural", "AER Nvidia OFA: Error", "AER Nvidia OFA: Bypass", "AER Nvidia OFA: Waiting"},
            {"AER Hybrid", "AER Hybrid + Neural", "AER Hybrid: Error", "AER Hybrid: Bypass", "AER Hybrid: Waiting"},
            {"AER FSR", "AER FSR + Neural", "AER FSR: Error", "AER FSR: Bypass", "AER FSR: Waiting"},
            {"AER DLSS-G", "AER DLSS-G + Neural", "AER DLSS-G: Error", "AER DLSS-G: Bypass", "AER DLSS-G: Waiting"},
            {"AER RIFE", "AER RIFE + Neural", "AER RIFE: Error", "AER RIFE: Bypass", "AER RIFE: Waiting"}};
        const int status=r.provider_error?2:active?(s.desired.nr_enabled&&r.nr_running?1:0):
            r.ofr_evidence.last_bypass_ms && r.ofr_evidence.last_bypass_ms>=r.ofr_evidence.last_output_ms?3:4;
        return names[route][status];
    }
    const auto now_tick = GetTickCount64();
    const bool telemetry_fresh = r.telemetry.updated_ms && now_tick >= r.telemetry.updated_ms &&
        now_tick - r.telemetry.updated_ms < 2000;
    const bool hybrid_guide_fallback = r.generation_mode == 3 && r.motion_source == 1 &&
        is_guide_fallback_state(r.generation_state);
    const bool auto_passthrough_1x = s.desired.enabled && !s.desired.ofr_enabled &&
        r.auto_multiplier_active && r.frame_multiplier == 1 &&
        (r.generation_state == GenerationState::ready || hybrid_guide_fallback) && !r.provider_error;
    const bool active = telemetry_fresh && (r.telemetry.generating || auto_passthrough_1x);
    if (active && (r.generation_mode == 0 || r.generation_mode == 3) && r.motion_source == 1 &&
        is_guide_fallback_state(r.generation_state)) return "Fallback";
    if (active) {
        const auto now=GetTickCount64();
        const bool fresh=r.heartbeat_ms && now>=r.heartbeat_ms && now-r.heartbeat_ms<2000;
        const bool afw=fresh && r.afw_running && s.desired.afw_mode!=0;
        const bool nr=fresh && r.nr_running && s.desired.nr_enabled;
        // Static views retain noexcept/zero allocation on both UI surfaces.
        // Columns: base, + AFW, + Neural, + AFW + Neural, + OSR, + OSR + Neural.
        static constexpr std::string_view names[8][6]={
            {"FidelityFX","FidelityFX + AFW","FidelityFX + Neural","FidelityFX + AFW + Neural","FidelityFX + OSR","FidelityFX + OSR + Neural"},
            {"Nvidia OFA","Nvidia OFA + AFW","Nvidia OFA + Neural","Nvidia OFA + AFW + Neural","Nvidia OFA + OSR","Nvidia OFA + OSR + Neural"},
            {"Nvidia OFA","Nvidia OFA + AFW","Nvidia OFA + Neural","Nvidia OFA + AFW + Neural","Nvidia OFA + OSR","Nvidia OFA + OSR + Neural"},
            {"Nvidia OFA","Nvidia OFA + AFW","Nvidia OFA + Neural","Nvidia OFA + AFW + Neural","Nvidia OFA + OSR","Nvidia OFA + OSR + Neural"},
            {"Hybrid","Hybrid + AFW","Hybrid + Neural","Hybrid + AFW + Neural","Hybrid + OSR","Hybrid + OSR + Neural"},
            {"FSR","FSR + AFW","FSR + Neural","FSR + AFW + Neural","FSR + OSR","FSR + OSR + Neural"},
            {"DLSS-G","DLSS-G + AFW","DLSS-G + Neural","DLSS-G + AFW + Neural","DLSS-G + OSR","DLSS-G + OSR + Neural"},
            {"RIFE","RIFE + AFW","RIFE + Neural","RIFE + AFW + Neural","RIFE + OSR","RIFE + OSR + Neural"}};
        const int route=r.generation_mode==1 ? 5 : r.generation_mode==2 ? 6 :
            r.generation_mode==4 ? 7 : r.generation_mode==3 ? 4 : std::clamp(s.desired.backend,0,3);
        // OSR replaces AFW as the eye renderer.
        const int osr=afw ? normalize_osr_reconstruction(s.desired.luke_osr) : 0;
        return names[route][osr==2 ? (nr?5:4) : (afw?1:0)+(nr?2:0)];
    }
    return r.ready ? "Real frames only" : "Waiting";
}
bool interface_generation_active(const Snapshot& s) noexcept {
    if(s.desired.enabled && s.desired.ofr_enabled)
        return interface_aer_active(s,GetTickCount64()) && !s.runtime.provider_error &&
            !(s.desired.frame_generation==4 && s.runtime.rife_error);
    if(s.connected && s.desired.enabled && s.desired.frame_generation==4 && s.runtime.rife_optimizing) {
        const auto& r=s.runtime;const auto now=GetTickCount64();
        return !r.pending && r.applied_revision==s.revision && r.generation_state!=GenerationState::paused &&
            r.telemetry.updated_ms && now>=r.telemetry.updated_ms && now-r.telemetry.updated_ms<2000 && r.telemetry.generating;
    }
    const auto text=interface_state_text(s);
    return s.desired.enabled && (text.starts_with("FidelityFX") || text.starts_with("Nvidia ") ||
        text.starts_with("RIFE") || text.starts_with("Hybrid") || text.starts_with("FSR") || text.starts_with("DLSS-G"));
}
bool interface_afw_only_active(const Snapshot& s,std::uint64_t now) noexcept {
    const auto& r=s.runtime;
    return s.connected && r.heartbeat_ms && now>=r.heartbeat_ms && now-r.heartbeat_ms<2000 &&
        !(s.desired.ofr_enabled && s.desired.enabled) && s.desired.afw_mode!=0 && r.afw_running &&
        (!s.desired.enabled || r.pacing_mode==kAfwOnlyPacingMode) && !r.pending && r.applied_revision==s.revision;
}
std::string_view swapchain_budget_warning(const SwapchainBudgetStatus& value) noexcept {
    if (value.fallback) return "Swapchain fallback: auxiliary allocation refused; synchronous Luke delivery is active until the game restarts.";
    if (value.refused) return "Swapchain allocation refused: one or more game outputs could not obtain generation resources.";
    if (value.unassigned_native) return "Unclassified native swapchain: an observed OpenXR output has no assigned owner. See Details.";
    if (value.other) return "Unclassified app swapchain: not observed in an eye or auxiliary layer. See handle and dimensions below.";
    return {};
}
std::string_view interface_reconstruction_text(const Snapshot& s,std::uint64_t now_ms) noexcept {
    const auto& r=s.runtime;
    if(s.desired.ofr_enabled && s.desired.enabled)return "OSR/AFW off, using AER Frame Gen";
    if(!s.connected || s.desired.afw_mode==0)return "OSR: Off";
    const bool osr=normalize_osr_reconstruction(s.desired.luke_osr)==2;
    const bool active=r.heartbeat_ms && now_ms>=r.heartbeat_ms && now_ms-r.heartbeat_ms<2000 &&
        r.afw_running && !r.afw_flat_scene;
    if(!active)return osr?"OSR: Off":"AFW: Off";
    if(osr)return r.luke_detected?"OSR: Luke Ross":r.uevr_osr?"OSR: UEVR":r.reframework_osr?"OSR: REFramework":"OSR: Unsupported source";
    return r.luke_detected?"AFW: Luke Ross":"AFW: Unsupported source";
}
std::string uevr_blocker_warning(std::uint32_t mask) {
    if (!mask) return {};
    std::string out = "UEVR setting blocking OSR / per-eye DLSS guides";
    if (mask & kUevrBlockerGhostingFix)
        out += "\n- Enable Ghosting Fix in UEVR (required for OSR, Hybrid, FSR, and DLSS-G).";
    if (mask & kUevrBlockerSyncNotVeryLate)
        out += "\n- Set UEVR Synchronization to Very Late (default).";
    else if (mask & kUevrBlockerSyncEarly)
        out += "\n- Set UEVR Synchronization to Very Late (or Late) for AER eye pacing and smooth stick turns.";
    if (mask & kUevrBlockerSplitScreen)
        out += "\n- Turn off UEVR SplitScreen compatibility.";
    if (mask & kUevrBlockerSceneView)
        out += "\n- Turn off UEVR SceneView compatibility.";
    return out;
}
std::string uevr_blocker_summary(std::uint32_t mask) {
    if (!mask) return {};
    std::string out;
    const auto add = [&](std::string_view part) {
        if (!out.empty()) out += ", ";
        out += part;
    };
    if (mask & kUevrBlockerGhostingFix) add("enable Ghosting Fix");
    if (mask & kUevrBlockerSyncNotVeryLate) add("set Sync to Very Late");
    else if (mask & kUevrBlockerSyncEarly) add("avoid Early Sync");
    if (mask & kUevrBlockerSplitScreen) add("disable SplitScreen");
    if (mask & kUevrBlockerSceneView) add("disable SceneView");
    return out.empty() ? std::string{} : "UEVR: " + out;
}
std::string_view luke_render_mode_name(int mode) noexcept {
    switch (mode) {
    case 0: return "AER v2";
    case 1: return "1/2 rate";
    case 2: return "1/3 rate";
    case 3: return "1/4 rate";
    case 4: return "1/5 rate";
    case 5: return "1/6 rate";
    case 6: return "Legacy AER";
    case 7: return "Mono";
    default: return {};
    }
}
std::string luke_non_legacy_aer_warning(int mode, bool aer_framegen) {
    if (mode < 0 || mode == kLukeRenderModeLegacyAer) return {};
    const auto name = luke_render_mode_name(mode);
    std::string out = name.empty()
        ? "Luke Ross is not set to Legacy AER"
        : "Luke Ross is set to " + std::string(name) + " (not Legacy AER)";
    out += "\nIn the Luke Ross mod menu, set Render mode to Legacy AER for ";
    out += aer_framegen ? "AER Frame Gen" : "OSR/AFW reconstruction";
    out += " to work properly.";
    return out;
}
std::string luke_non_legacy_aer_summary(int mode) {
    if (mode < 0 || mode == kLukeRenderModeLegacyAer) return {};
    const auto name = luke_render_mode_name(mode);
    if (name.empty()) return "Luke Ross: set Render mode to Legacy AER";
    return "Luke Ross: set Render mode to Legacy AER (currently " + std::string(name) + ")";
}
std::string interface_status_text(const Snapshot& s,bool include_reconstruction) {
    if (!s.connected) return "No active game";
    std::string result;
    const auto add = [&](std::string_view text) {
        if (text.empty() || result.find(text) != std::string::npos) return;
        if (!result.empty()) result += " | "; result += text;
    };
    const auto& r = s.runtime;
    if(s.desired.enabled && s.desired.frame_generation==4) {
        if(r.rife_error==1)add("TensorRT compilation timed out; PyTorch fallback");
        else if(r.rife_error==2)add("TensorRT unavailable; PyTorch fallback");
        else if(r.rife_error)add("TensorRT optimization failed; PyTorch fallback (see RIFECache build log)");
        else if (r.rife_optimizing) {
            const auto& compile = r.rife_compile;
            if (compile.limit_seconds && !r.pending && r.applied_revision == s.revision &&
                r.generation_state != GenerationState::paused) {
                const char* phase = "compiling";
                switch (compile.phase) {
                case RifeCompilePhase::waiting: phase = "waiting for builder"; break;
                case RifeCompilePhase::loading: phase = "loading compiler"; break;
                case RifeCompilePhase::exporting: phase = "exporting ONNX"; break;
                case RifeCompilePhase::building: phase = "building engine"; break;
                default: break;
                }
                const unsigned elapsed = std::min(compile.elapsed_seconds, compile.limit_seconds);
                const unsigned limit = compile.limit_seconds;
                char progress[64]{};
                std::snprintf(progress,sizeof(progress),"RIFE %s %u:%02u / %u:%02u",
                    phase,elapsed/60,elapsed%60,limit/60,limit%60);
                add(progress);
            } else {
                add("Optimizing, please wait");
            }
        }
        else if(r.rife_vulkan)add("Vulkan RIFE (experimental)");
        else if(r.rife_airframe_active)add("AirFrameXR CUDA");
        else if(r.rife_tensorrt)add("TensorRT FP16");
    }
    if (r.shared_queue) add("Shared queue");
    if(pacing_comparison_runtime(r) && r.pacing_mode>=0 && r.pacing_mode!=kAfwOnlyPacingMode && r.pacing_mode!=kIndependentPacingMode && r.pacing_mode!=s.desired.pacing_mode)
        add("Applying pacing policy");
    switch (r.generation_state) {
    case GenerationState::missing_motion: add("Missing game vectors"); break;
    case GenerationState::missing_depth: add("Missing depth"); break;
    case GenerationState::invalid_guides: add("Invalid vectors / guide identity"); break;
    case GenerationState::invalid_stereo: add("Missing stereo pair"); break;
    case GenerationState::temporal_mismatch: add("Frame mismatch / missing history pair"); break;
    case GenerationState::output_mismatch: add("Game output does not match the eye image"); break;
    case GenerationState::queue_mismatch: add("Queue mismatch"); break;
    case GenerationState::unavailable: add("DLSS-G provider unavailable"); break;
    case GenerationState::runtime_missing: add("FSR provider missing"); break;
    case GenerationState::initialization_failed: add("Provider initialization failed"); break;
    case GenerationState::dispatch_failed: add(r.generation_mode == 2 ? "NGX rejected generation" : r.generation_mode == 1 ? "FSR rejected generation" : "OFXR rejected generation"); break;
    case GenerationState::native_declined: add("NGX refused interpolation"); break;
    case GenerationState::multi_frame_unsupported: add("Native 3X unsupported: using 2X"); break;
    case GenerationState::recovering: add("Priming fresh stereo history"); break;
    case GenerationState::busy: add("Capture / GPU output busy"); break;
    default: break;
    }
    add(std::string_view(r.message, std::find(std::begin(r.message), std::end(r.message), '\0') - std::begin(r.message)));
    if (r.provider_error) {
        char code[48]{};
        std::snprintf(code, sizeof(code), "NGX result 0x%08X", r.provider_error);
        add(code);
    }
    if (r.overlay_limit_mask) add("Overlay swapchain limit reached");
    if (r.uevr_blocker_mask) add(uevr_blocker_summary(r.uevr_blocker_mask));
    const bool luke_needs_legacy_aer = (s.desired.enabled && s.desired.ofr_enabled) || s.desired.afw_mode != 0;
    if (luke_needs_legacy_aer && luke_non_legacy_aer(r))
        add(luke_non_legacy_aer_summary(r.luke_render_mode));
    if (r.luke_detected) add("Luke Ross detected");
    if (r.uevr_osr) add("UEVR Alternating detected");
    if (r.reframework_osr) add("REFramework AFR detected");
    if (r.vulkan_detected) add("Vulkan detected");
    if (r.vulkan_capture_suspended) add((r.generation_mode == 0 || r.generation_mode == 3)
        ? "Vulkan game-vector capture suspended: OFXR uses optical flow"
        : "Vulkan game-vector capture suspended: FSR / DLSS-G real-frame bypass");
    const auto now=GetTickCount64();
    const bool generating=r.telemetry.updated_ms && now>=r.telemetry.updated_ms &&
        now-r.telemetry.updated_ms<2000 && r.telemetry.generating;
    const bool runtime_fresh=r.heartbeat_ms && now>=r.heartbeat_ms && now-r.heartbeat_ms<2000;
    const auto generator=r.generation_mode==1 ? "FSR" : r.generation_mode==2 ? "DLSS-G" : "OFXR";
    add(std::string(generator)+(s.desired.enabled ? (generating ? ": Active" : ": Waiting") : ": Off"));
    if(include_reconstruction)add(interface_reconstruction_text(s,now));
    add(!s.desired.nr_enabled ? "Neural Render: Off" : runtime_fresh && r.nr_running ? "Neural Render: Active" :
        r.nr_model_missing ? "Neural Render: Model missing" : "Neural Render: Waiting");
    return result;
}

namespace {
struct MouseMotionEntry {
    std::uint64_t time_ms{};
    float dx{};
    float dy{};
    bool raw{};
};
struct MouseMotionState {
    std::mutex mutex;
    std::array<MouseMotionEntry, 32> ring{};
    std::size_t cursor{};
    std::uint64_t last_any_ms{};
    std::uint64_t last_raw_ms{};
};
MouseMotionState& mouse_motion_state() noexcept {
    static MouseMotionState state;
    return state;
}
} // namespace

void note_mouse_motion(float dx, float dy, bool raw_source) noexcept {
    if (!std::isfinite(dx) || !std::isfinite(dy)) return;
    if (std::abs(dx) < 1.0e-3F && std::abs(dy) < 1.0e-3F) return;
    const std::uint64_t now_ms = GetTickCount64();
    auto& s = mouse_motion_state();
    std::scoped_lock lock(s.mutex);
    s.ring[s.cursor % s.ring.size()] = {now_ms, dx, dy, raw_source};
    ++s.cursor;
    s.last_any_ms = now_ms;
    if (raw_source) s.last_raw_ms = now_ms;
}

void reset_mouse_motion() noexcept {
    auto& s = mouse_motion_state();
    std::scoped_lock lock(s.mutex);
    s.ring = {};
    s.cursor = 0;
    s.last_any_ms = 0;
    s.last_raw_ms = 0;
}

MouseMotionSample sample_mouse_motion(std::uint64_t now_ms) noexcept {
    constexpr std::uint64_t kActiveWindowMs = 200;
    constexpr std::uint64_t kShortDeltaWindowMs = 70;
    constexpr std::uint64_t kLongDeltaWindowMs = 160;
    MouseMotionSample out{};
    auto& s = mouse_motion_state();
    std::scoped_lock lock(s.mutex);
    if (s.last_any_ms == 0 || now_ms < s.last_any_ms || (now_ms - s.last_any_ms) > kActiveWindowMs) {
        return out;
    }
    out.active = true;
    const bool prefer_raw = s.last_raw_ms != 0 && now_ms >= s.last_raw_ms &&
        (now_ms - s.last_raw_ms) <= kActiveWindowMs;
    float short_dx = 0.0F, short_dy = 0.0F;
    float long_dx = 0.0F, long_dy = 0.0F;
    for (const auto& entry : s.ring) {
        if (entry.time_ms == 0 || now_ms < entry.time_ms) continue;
        if (prefer_raw && !entry.raw) continue;
        const std::uint64_t age = now_ms - entry.time_ms;
        if (age <= kShortDeltaWindowMs) {
            short_dx += entry.dx;
            short_dy += entry.dy;
        }
        if (age <= kLongDeltaWindowMs) {
            long_dx += entry.dx;
            long_dy += entry.dy;
        }
    }
    if (short_dx * short_dx + short_dy * short_dy >= 1.0F) {
        out.dx = short_dx;
        out.dy = short_dy;
        out.has_delta = true;
    } else if (long_dx * long_dx + long_dy * long_dy >= 1.0F) {
        out.dx = long_dx;
        out.dy = long_dy;
        out.has_delta = true;
    }
    return out;
}

} // namespace xrfg::autonomous
