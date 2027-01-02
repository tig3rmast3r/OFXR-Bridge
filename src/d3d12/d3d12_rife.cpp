#include "xrfg/d3d12_rife.hpp"
#include "rife_airframe_inproc.hpp"
#include "xrfg/gpu_route_support.hpp"
#include "xrfg/bridge_flight_logger.hpp"
#include "xrfg/rife_runtime_locator.hpp"
#include "xrfg/rife_runtime_lease.hpp"
#include "rife_pack_shader.hpp"
#include "rife_clear_splat_shader.hpp"
#include "rife_splat_mv_shader.hpp"
#include "rife_build_still_mask_shader.hpp"
#include "rife_dilate_still_mask_shader.hpp"
#include "rife_coarse_still_mask_shader.hpp"
#include "rife_reduce_still_mask_shader.hpp"
#include "rife_vertex_shader.hpp"
#include "rife_unpack_shader.hpp"
#include <windows.h>
#include <filesystem>
#include <sstream>
#include <map>
#include <atomic>
#include <algorithm>
#include <vector>
#include <cmath>
#include <cstring>
#include <stdexcept>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <limits>
#include <thread>

namespace xrfg { namespace {
using Microsoft::WRL::ComPtr;
void check(HRESULT hr) { if(FAILED(hr)) throw hr; }
template<class F>
void rife_phase(BridgeFlightLogger* logger,BridgeFlightOperation operation,
    std::uint64_t id,std::uint64_t dimensions,std::uint64_t fraction_eyes,F&& run){
    if(!logger){run();return;}
    const auto token=logger->begin(operation,id,dimensions,fraction_eyes);
    try{run();logger->end(token,operation,S_OK,id,dimensions,fraction_eyes);}
    catch(HRESULT hr){logger->end(token,operation,hr,id,dimensions,fraction_eyes);throw;}
    catch(...){logger->end(token,operation,E_FAIL,id,dimensions,fraction_eyes);throw;}
}
struct Handle {
    HANDLE value{};
    ~Handle(){ if(value && value!=INVALID_HANDLE_VALUE) CloseHandle(value); }
    Handle()=default; Handle(const Handle&)=delete; Handle& operator=(const Handle&)=delete;
    void reset(HANDLE h=nullptr){if(value)CloseHandle(value);value=h;}
};
std::filesystem::path runtime_path(bool native) {
    HMODULE module{};
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&runtime_path),&module);
    wchar_t file[32768]{}; if(!GetModuleFileNameW(module,file,32768))throw E_FAIL;
    const auto directory=std::filesystem::path(file).parent_path();
    if(!native){
        const auto runtime=staged_rife_runtime(directory);
        if(!runtime.empty())return runtime;
        throw HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
    }
    std::ifstream ini(directory/L"ofxr_bridge.ini",std::ios::binary);
    for(std::string line;std::getline(ini,line);){
        constexpr std::string_view key="rife_airframe_dir=";
        if(!line.empty() && line.back()=='\r')line.pop_back();
        if(line.starts_with(key) && line.size()<32000){
            const auto path=std::filesystem::u8path(line.substr(key.size()));
            if(path.is_absolute())return path;
            break;
        }
    }
    if(std::filesystem::is_regular_file(directory/L"airframe/airframexr_rife.dll") ||
       std::filesystem::is_regular_file(directory/L"airframe/ofxr_rife_cuda.exe"))return directory/L"airframe";
    throw HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND);
}
bool use_inproc_airframe() noexcept {
#if defined(_M_X64) || defined(__x86_64__)
    wchar_t value[16]{};
    const DWORD length = GetEnvironmentVariableW(L"OFXR_RIFE_OUT_OF_PROCESS", value, 16);
    return !(length > 0 && value[0] == L'1');
#else
    return false;
#endif
}
class Worker {
    RifeRuntimeReadLease runtime_lease_;
    Handle process_,input_,output_,job_;
    std::mutex mutex_;
    std::string line_;
    std::atomic<bool> live_{};
    bool fraction_batch_{};
    bool vulkan_{};
    bool memory_after_inference_{}; // protected by the transaction mutex
    std::atomic<bool> optimizing_{}, tensorrt_{}, airframe_{};
    std::atomic<unsigned> optimization_error_{};
    std::atomic<RifeCompileProgress> compile_progress_{};
    std::atomic<std::uint64_t> execution_updated_ms_{};
    std::atomic<std::uint64_t> memory_until_{};
    std::mutex memory_mutex_;
    RifeMemoryStatus memory_{};
    std::mutex memory_wakeup_mutex_;
    std::condition_variable memory_wakeup_;
    std::jthread memory_sampler_;
    void sample_memory(std::stop_token stop) noexcept {
        SetThreadPriority(GetCurrentThread(),THREAD_PRIORITY_BELOW_NORMAL);
        std::unique_lock wake(memory_wakeup_mutex_);
        while(!stop.stop_requested()) {
            memory_wakeup_.wait_for(wake,std::chrono::seconds(1),[&]{return stop.stop_requested() || GetTickCount64()<memory_until_.load(std::memory_order_relaxed);});
            if(stop.stop_requested())break;
            if(GetTickCount64()>=memory_until_.load(std::memory_order_relaxed))continue;
            wake.unlock();
            // Never wait behind an inference or send concurrent pipe messages.
            // Active inference can still piggyback the existing memory receipt.
            {
                std::unique_lock transaction(mutex_,std::try_to_lock);
                if(transaction.owns_lock() && alive()) {
                    bool stale{};
                    {std::scoped_lock sample(memory_mutex_);stale=GetTickCount64()-memory_.updated_ms>=1000;}
                    if(stale)request_locked("{\"op\":\"memory\"}");
                }
            }
            wake.lock();
            memory_wakeup_.wait_for(wake,std::chrono::seconds(1),[&]{return stop.stop_requested();});
        }
    }
    static bool number(const std::string& text,const char* key,std::uint64_t& out) noexcept {
        auto at=text.find(key);if(at==std::string::npos)return false;
        at=text.find(':',at);if(at==std::string::npos)return false;
        ++at;while(at<text.size() && text[at]==' ')++at;
        const auto parsed=std::from_chars(text.data()+at,text.data()+text.size(),out);
        return parsed.ec==std::errc{};
    }
    static bool boolean(const std::string& text,const char* key) noexcept {
        auto at=text.find(key);if(at==std::string::npos)return false;
        at=text.find(':',at);if(at==std::string::npos)return false;
        ++at;while(at<text.size() && (text[at]==' ' || text[at]=='\t'))++at;
        return text.compare(at,4,"true")==0;
    }
    std::string read(DWORD timeout) {
        const auto deadline=GetTickCount64()+timeout;
        for(;;){
            if(auto newline=line_.find('\n');newline!=std::string::npos){auto out=line_.substr(0,newline);line_.erase(0,newline+1);return out;}
            char data[4096];DWORD count{};Handle event;event.value=CreateEventW(nullptr,TRUE,FALSE,nullptr);
            if(!event.value)throw E_FAIL;
            OVERLAPPED operation{};operation.hEvent=event.value;
            if(!ReadFile(output_.value,data,sizeof(data),&count,&operation)){
                if(GetLastError()!=ERROR_IO_PENDING)throw E_FAIL;
                HANDLE waiters[]{event.value,process_.value};
                const auto now=GetTickCount64();
                const auto wait=WaitForMultipleObjects(2,waiters,FALSE,now>=deadline?0:static_cast<DWORD>(deadline-now));
                if(wait!=WAIT_OBJECT_0){
                    CancelIoEx(output_.value,&operation);
                    GetOverlappedResult(output_.value,&operation,&count,TRUE);
                    throw HRESULT_FROM_WIN32(ERROR_TIMEOUT);
                }
                if(!GetOverlappedResult(output_.value,&operation,&count,FALSE))throw E_FAIL;
            }
            if(!count)throw E_FAIL;line_.append(data,count);if(line_.size()>65536)throw E_FAIL;
        }
    }
    void stop() noexcept {
        live_=false;optimizing_=false;tensorrt_=false;execution_updated_ms_=0;input_.reset();
        if(process_.value && WaitForSingleObject(process_.value,500)!=WAIT_OBJECT_0){TerminateProcess(process_.value,1);WaitForSingleObject(process_.value,5000);}
        process_.reset();output_.reset();job_.reset();
    }
public:
    explicit Worker(bool native){
        auto root=runtime_path(native);
        vulkan_=!native && std::filesystem::is_regular_file(root/L"vulkan/backend.json");
        if(!native && !runtime_lease_.acquire(root))throw HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION);
        SECURITY_ATTRIBUTES security{sizeof(security),nullptr,TRUE};
        Handle child_input,child_output;
        HANDLE parent_write{};
        if(!CreatePipe(&child_input.value,&parent_write,&security,0))throw E_FAIL;
        input_.value=parent_write;
        // An overlapped reply pipe wakes on completion. Polling Sleep(1)
        // otherwise adds scheduler-dependent gaps to every inference pair.
        static std::atomic_uint64_t pipe_sequence{};
        const std::wstring pipe_name=L"\\\\.\\pipe\\OFXR-RIFE-"+std::to_wstring(GetCurrentProcessId())+L"-"+std::to_wstring(GetTickCount64())+L"-"+std::to_wstring(++pipe_sequence);
        output_.value=CreateNamedPipeW(pipe_name.c_str(),PIPE_ACCESS_INBOUND|FILE_FLAG_OVERLAPPED|FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_BYTE|PIPE_READMODE_BYTE|PIPE_WAIT|PIPE_REJECT_REMOTE_CLIENTS,1,4096,4096,0,nullptr);
        if(output_.value==INVALID_HANDLE_VALUE)throw E_FAIL;
        child_output.value=CreateFileW(pipe_name.c_str(),GENERIC_WRITE,0,&security,OPEN_EXISTING,0,nullptr);
        if(child_output.value==INVALID_HANDLE_VALUE)throw E_FAIL;
        Handle connected;connected.value=CreateEventW(nullptr,TRUE,FALSE,nullptr);OVERLAPPED connection{};connection.hEvent=connected.value;
        if(!ConnectNamedPipe(output_.value,&connection)){
            const auto error=GetLastError();
            if(error==ERROR_IO_PENDING){
                DWORD transferred{};
                if(WaitForSingleObject(connected.value,5000)!=WAIT_OBJECT_0){
                    CancelIoEx(output_.value,&connection);GetOverlappedResult(output_.value,&connection,&transferred,TRUE);throw E_FAIL;
                }
                if(!GetOverlappedResult(output_.value,&connection,&transferred,FALSE))throw E_FAIL;
            }else if(error!=ERROR_PIPE_CONNECTED)throw E_FAIL;
        }
        SetHandleInformation(input_.value,HANDLE_FLAG_INHERIT,0);
        SetHandleInformation(output_.value,HANDLE_FLAG_INHERIT,0);
        Handle error;
        error.value=CreateFileW(L"NUL",GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_WRITE,&security,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
        STARTUPINFOEXW startup{};startup.StartupInfo.cb=sizeof(startup);startup.StartupInfo.dwFlags=STARTF_USESTDHANDLES;
        startup.StartupInfo.hStdInput=child_input.value;startup.StartupInfo.hStdOutput=child_output.value;startup.StartupInfo.hStdError=error.value;
        SIZE_T bytes{};InitializeProcThreadAttributeList(nullptr,1,0,&bytes);std::vector<std::byte> attributes(bytes);
        startup.lpAttributeList=reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
        if(!InitializeProcThreadAttributeList(startup.lpAttributeList,1,0,&bytes))throw E_FAIL;
        HANDLE inherited[]{child_input.value,child_output.value,error.value};
        if(!UpdateProcThreadAttribute(startup.lpAttributeList,0,PROC_THREAD_ATTRIBUTE_HANDLE_LIST,inherited,sizeof(inherited),nullptr,nullptr)){
            DeleteProcThreadAttributeList(startup.lpAttributeList);throw E_FAIL;
        }
        wchar_t system[32768]{};GetWindowsDirectoryW(system,32768);
        // No ambient Python, Conda, CUDA or game-local DLL search paths.
        std::vector<std::wstring> vars{L"SystemRoot="+std::wstring(system),L"WINDIR="+std::wstring(system),
            L"PATH="+(root/L"python").wstring()+L";"+(root/L"python/Lib/site-packages/torch/lib").wstring()+L";"+std::wstring(system)+L"\\System32"};
        wchar_t temp[32768]{};if(GetTempPathW(32768,temp)){vars.push_back(L"TEMP="+std::wstring(temp));vars.push_back(L"TMP="+std::wstring(temp));}
        // One per-user engine cache; keep Python/CUDA search paths scrubbed.
        wchar_t local_appdata[32768]{};
        if(GetEnvironmentVariableW(L"LOCALAPPDATA",local_appdata,32768))
            vars.push_back(L"LOCALAPPDATA="+std::wstring(local_appdata));
        wchar_t force_fp16[16]{};
        const DWORD force_fp16_len=GetEnvironmentVariableW(L"OFXR_RIFE_FORCE_FP16",force_fp16,16);
        if(force_fp16_len>0 && force_fp16_len<16)
            vars.push_back(L"OFXR_RIFE_FORCE_FP16="+std::wstring(force_fp16,force_fp16_len));
        std::sort(vars.begin(),vars.end());std::wstring environment;for(auto& var:vars){environment+=var;environment+=L'\0';}environment+=L'\0';
        auto python=root/(native?L"ofxr_rife_cuda.exe":vulkan_?L"vulkan/ofxr_rife_vulkan.exe":L"python/python.exe");
        std::wstring command=(native||vulkan_)?L"\""+python.wstring()+L"\" --worker \""+root.wstring()+L"\"":
            L"\""+python.wstring()+L"\" -I -u \""+(root/L"app/worker.py").wstring()+L"\"";
        PROCESS_INFORMATION info{};
        auto created=CreateProcessW(python.c_str(),command.data(),nullptr,nullptr,TRUE,
            CREATE_NO_WINDOW|CREATE_UNICODE_ENVIRONMENT|EXTENDED_STARTUPINFO_PRESENT|CREATE_SUSPENDED,
            environment.data(),root.c_str(),&startup.StartupInfo,&info);
        DeleteProcThreadAttributeList(startup.lpAttributeList);
        if(!created)throw HRESULT_FROM_WIN32(GetLastError());
        process_.value=info.hProcess;Handle thread;thread.value=info.hThread;
        job_.value=CreateJobObjectW(nullptr,nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};limits.BasicLimitInformation.LimitFlags=JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if(!job_.value || !SetInformationJobObject(job_.value,JobObjectExtendedLimitInformation,&limits,sizeof(limits)) || !AssignProcessToJobObject(job_.value,process_.value)){
            TerminateProcess(process_.value,1);throw E_FAIL;
        }
        ResumeThread(thread.value);child_input.reset();child_output.reset();
        try{const auto hello=read(60000);std::uint64_t protocol{};if(!number(hello,"\"protocol\"",protocol)||protocol!=2||!boolean(hello,"\"ok\""))throw E_FAIL;fraction_batch_=boolean(hello,"\"fraction_batch\"");live_=true;
            memory_sampler_=std::jthread([this](std::stop_token token){sample_memory(token);});
        }catch(...){stop();throw;}
    }
    ~Worker(){
        if(memory_sampler_.joinable()){memory_sampler_.request_stop();memory_wakeup_.notify_all();memory_sampler_.join();}
        stop();
    }
    bool alive() const noexcept {return live_.load(std::memory_order_acquire);}
    bool fraction_batch() const noexcept {return fraction_batch_;}
    bool vulkan() const noexcept {return vulkan_;}
    RifeExecutionStatus execution() const noexcept {
        const auto updated=execution_updated_ms_.load(std::memory_order_acquire);
        const auto now=GetTickCount64();
        const bool active=alive() && updated && now>=updated && now-updated<5000;
        const bool optimizing=active && optimizing_.load(std::memory_order_relaxed);
        return {updated,active,optimizing,
            active && tensorrt_.load(std::memory_order_relaxed),
            active?optimization_error_.load(std::memory_order_relaxed):0U,active&&vulkan_,
            optimizing && !vulkan_ ? compile_progress_.load(std::memory_order_relaxed) : RifeCompileProgress{},
            active && airframe_.load(std::memory_order_relaxed)};
    }
    RifeMemoryStatus memory(bool request) noexcept {
        const auto now=GetTickCount64();
        if(request){memory_until_.store(now+2000,std::memory_order_relaxed);memory_wakeup_.notify_one();}
        std::unique_lock lock(memory_mutex_,std::try_to_lock);
        RifeMemoryStatus result;
        if(lock.owns_lock())result=memory_;
        result.active=alive();
        result.valid=result.active && result.valid && now-result.updated_ms<5000;
        return result;
    }
    HANDLE process()const{return process_.value;}
    HRESULT request(const std::string& message,std::int32_t* backend_flags=nullptr) noexcept {
        std::scoped_lock lock(mutex_);
        return request_locked(message,backend_flags);
    }
private:
    HRESULT request_locked(const std::string& message,std::int32_t* backend_flags=nullptr) noexcept {
        if(!live_)return E_FAIL;
        try{
            auto text=message;
            const bool inference=text.find("\"op\":\"infer\"")!=std::string::npos || text.find("\"op\":\"infer_batch\"")!=std::string::npos;
            if(text.find("\"op\":\"configure\"")!=std::string::npos || text.find("\"op\":\"release\"")!=std::string::npos)
                memory_after_inference_=false;
            if(GetTickCount64()<memory_until_.load(std::memory_order_relaxed) && inference){
                std::scoped_lock sample(memory_mutex_);
                // An idle pre-CUDA receipt must not suppress the first sample
                // after a configuration actually allocates inference resources.
                if(!memory_after_inference_ || GetTickCount64()-memory_.updated_ms>=1000){text.pop_back();text+=",\"memory\":true}";}
            }
            text+="\n";DWORD written{};
            if(!WriteFile(input_.value,text.data(),static_cast<DWORD>(text.size()),&written,nullptr)||written!=text.size())throw E_FAIL;
            const auto reply=read(vulkan_ && text.find("\"op\":\"configure\"")!=std::string::npos?300000:30000);
            if(vulkan_ && boolean(reply,"\"ok\"") && boolean(reply,"\"preparing\"")){
                optimizing_.store(true,std::memory_order_relaxed);execution_updated_ms_=GetTickCount64();
                return E_PENDING; // Owned compiler is running; keep this worker alive.
            }
            if(!boolean(reply,"\"ok\"")){
                // An older/custom worker may lack this diagnostic command.
                // An explicit refusal leaves memory unavailable, never kills
                // a functioning inference worker or changes its execution state.
                if(message=="{\"op\":\"memory\"}")return E_NOTIMPL;
                throw E_FAIL;
            }
            if(inference) {
                const bool optimizing=boolean(reply,"\"optimizing\"");
                optimizing_.store(optimizing,std::memory_order_relaxed);
                // Protocol values are emitted by our owned portable worker.
                auto backend=reply.find("\"backend\"");
                backend=backend==std::string::npos?backend:reply.find(':',backend);
                const auto value=backend==std::string::npos?backend:reply.find('"',backend+1);
                const bool tensorrt=value!=std::string::npos && reply.compare(value,10,"\"tensorrt\"")==0;
                tensorrt_.store(tensorrt,std::memory_order_relaxed);
                const bool airframe=value!=std::string::npos && reply.compare(value,10,"\"airframe\"")==0;
                airframe_.store(airframe,std::memory_order_relaxed);
                const auto error_at=reply.find("\"optimization_error\"");
                const unsigned error=error_at==std::string::npos?0U:
                    reply.find("timed out",error_at)!=std::string::npos?1U:
                    reply.find("not installed",error_at)!=std::string::npos ||
                    reply.find("unavailable",error_at)!=std::string::npos?2U:3U;
                optimization_error_.store(error,std::memory_order_relaxed);
                RifeCompileProgress progress;
                std::uint64_t seconds{}, limit{}, phase{};
                if (optimizing && !vulkan_ && !error &&
                    number(reply,"\"compile_limit\"",limit) && limit && limit <= std::numeric_limits<std::uint16_t>::max() &&
                    number(reply,"\"compile_elapsed\"",seconds)) {
                    progress.elapsed_seconds=static_cast<std::uint16_t>(std::min(seconds,limit));
                    progress.limit_seconds=static_cast<std::uint16_t>(limit);
                    if (number(reply,"\"compile_phase\"",phase) &&
                        phase <= static_cast<std::uint64_t>(RifeCompilePhase::building))
                        progress.phase=static_cast<RifeCompilePhase>(phase);
                }
                compile_progress_.store(progress,std::memory_order_relaxed);
                const auto updated=GetTickCount64();
                execution_updated_ms_.store(updated,std::memory_order_release);
                if(backend_flags){
                    std::uint64_t profile{};if(vulkan_)number(reply,"\"precision_profile\"",profile);
                    *backend_flags=(tensorrt?1:0)|(optimizing?2:0)|4|(error?8:0)|(vulkan_?16:0)|(airframe?32:0)|
                        (profile<=255?static_cast<std::int32_t>(profile<<8):0);
                }
            }
            std::uint64_t usage{},reserved{};
            if(number(reply,"\"vram_private\"",usage) && number(reply,"\"torch_reserved\"",reserved)){
                std::scoped_lock sample(memory_mutex_);
                memory_={GetTickCount64(),usage,reserved,GetProcessId(process_.value),true,true};
                if(inference)memory_after_inference_=true;
            }
            return S_OK;
        }catch(HRESULT hr){stop();return hr;}catch(...){stop();return E_FAIL;}
    }
};
std::mutex registry_mutex;
std::map<std::pair<std::uint64_t,bool>,std::weak_ptr<Worker>> workers;
std::shared_ptr<Worker> worker_for(std::uint64_t luid,bool native){
    std::scoped_lock lock(registry_mutex);auto worker=workers[{luid,native}].lock();
    if(!worker || !worker->alive()){worker=std::make_shared<Worker>(native);workers[{luid,native}]=worker;}return worker;
}
std::atomic_uint64_t identifiers{1};
std::atomic<int> g_rife_anti_shimmer{0};
constexpr UINT kRifeDescriptorStride = 13U;
constexpr UINT kRifeRootConstantCount = 54U;
constexpr UINT kRifeStillSlices = 4U;
std::array<float,4> quat_conj(const std::array<float,4>& q) noexcept {
    return {-q[0],-q[1],-q[2],q[3]};
}
std::array<float,4> quat_mul(const std::array<float,4>& a,const std::array<float,4>& b) noexcept {
    return {
        a[3]*b[0]+a[0]*b[3]+a[1]*b[2]-a[2]*b[1],
        a[3]*b[1]-a[0]*b[2]+a[1]*b[3]+a[2]*b[0],
        a[3]*b[2]+a[0]*b[1]-a[1]*b[0]+a[2]*b[3],
        a[3]*b[3]-a[0]*b[0]-a[1]*b[1]-a[2]*b[2]
    };
}
D3D12_SHADER_RESOURCE_VIEW_DESC null_motion_srv() noexcept {
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format=DXGI_FORMAT_R16G16_FLOAT;
    srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2DArray.MipLevels=1;
    srv.Texture2DArray.ArraySize=1;
    return srv;
}
D3D12_SHADER_RESOURCE_VIEW_DESC null_splat_srv() noexcept {
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format=DXGI_FORMAT_R32_UINT;
    srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2DArray.MipLevels=1;
    srv.Texture2DArray.ArraySize=1;
    return srv;
}
D3D12_UNORDERED_ACCESS_VIEW_DESC null_splat_uav() noexcept {
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format=DXGI_FORMAT_R32_UINT;
    uav.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
    uav.Texture2DArray.ArraySize=1;
    return uav;
}
D3D12_SHADER_RESOURCE_VIEW_DESC null_still_srv() noexcept {
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Format=DXGI_FORMAT_R8_UINT;
    srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.Texture2DArray.MipLevels=5;
    srv.Texture2DArray.ArraySize=1;
    return srv;
}
D3D12_UNORDERED_ACCESS_VIEW_DESC null_still_uav(UINT mip=0) noexcept {
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
    uav.Format=DXGI_FORMAT_R8_UINT;
    uav.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
    uav.Texture2DArray.MipSlice=mip;
    uav.Texture2DArray.ArraySize=1;
    return uav;
}
D3D12_RESOURCE_BARRIER barrier(ID3D12Resource* resource,D3D12_RESOURCE_STATES from,D3D12_RESOURCE_STATES to){
    D3D12_RESOURCE_BARRIER b{};b.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;b.Transition={resource,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,from,to};return b;
}
struct Params{
    std::array<float,4> rotation,source_fov,target_fov,rect;
    UINT width,height,slice,offset,texture_width,texture_height,proxy,reserved;
    std::array<float,4> rotation_a,fov_a;
    std::array<float,4> mv_output_rect,mv_sample_rect;
    std::array<float,2> mv_scale,mv_jitter_delta;
    UINT splat_width,splat_height,splat_eye,splat_mv_origin;
    std::array<float,4> ref_rotation;
    UINT hud_flags,still_dims;
};
static_assert(sizeof(Params)==kRifeRootConstantCount*4);
std::array<float,4> tangents(const D3D12FieldOfView& f){return {std::tan(f.angle_left),std::tan(f.angle_right),std::tan(f.angle_up),std::tan(f.angle_down)};}
D3D12ImageRect rect_of(const D3D12ReprojectionView& view,const D3D12_RESOURCE_DESC& d){
    return view.image_rect.width&&view.image_rect.height?view.image_rect:D3D12ImageRect{0,0,static_cast<UINT>(d.Width),d.Height};
}

}
RifeMemoryStatus rife_memory_for_adapter(LUID adapter,bool request) noexcept {
    try{
        std::uint64_t key{};std::memcpy(&key,&adapter,sizeof(key));
#if defined(_M_X64) || defined(__x86_64__)
        if(auto inproc=rife_inproc::inproc_memory_for_adapter(key); inproc.active)return inproc;
#endif
        std::unique_lock lock(registry_mutex,std::try_to_lock);
        if(!lock.owns_lock())return {0,0,0,0,true,false};
        auto found=workers.find({key,true});
        if(found==workers.end()||found->second.expired())found=workers.find({key,false});if(found==workers.end())return {};
        auto worker=found->second.lock();lock.unlock();
        return worker?worker->memory(request):RifeMemoryStatus{};
    }catch(...){return {};}
}
RifeExecutionStatus rife_execution_status() noexcept {
    try {
        RifeExecutionStatus result;
#if defined(_M_X64) || defined(__x86_64__)
        result=rife_inproc::inproc_execution_status();
#endif
        std::unique_lock lock(registry_mutex,std::try_to_lock);
        if(!lock.owns_lock())return result;
        std::uint64_t compile_updated{};
        for(const auto& [luid,weak]:workers) {
            if(auto worker=weak.lock()) {
                const auto value=worker->execution();
                if(!value.active)continue;
                result.updated_ms=std::max(result.updated_ms,value.updated_ms);
                result.active=true;result.optimizing|=value.optimizing;result.tensorrt|=value.tensorrt;
                result.vulkan|=value.vulkan;result.airframe|=value.airframe;
                result.error=std::max(result.error,value.error);
                if (value.compile.limit_seconds && value.updated_ms >= compile_updated) {
                    result.compile=value.compile;
                    compile_updated=value.updated_ms;
                }
            }
        }
        return result;
    }catch(...){return {};}
}
struct D3D12Rife::Impl{
    ComPtr<ID3D12Device> device;ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12RootSignature> root;ComPtr<ID3D12PipelineState> pack,clear_splat,splat_mv,build_still,dilate_still,coarse_still,reduce_still,unpack;
    ComPtr<ID3D12DescriptorHeap> heap,rtvs;
    std::array<ComPtr<ID3D12CommandAllocator>,2> allocators;
    std::array<ComPtr<ID3D12GraphicsCommandList>,2> lists;
    ID3D12GraphicsCommandList* commands{};
    ComPtr<ID3D12Fence> fence;Handle event;
    ComPtr<ID3D12Fence> interop_fence;
    std::uint64_t interop_value{};
    std::array<ComPtr<ID3D12Resource>,3> buffers;
    ComPtr<ID3D12Resource> mv_splat;
    UINT mv_splat_width{},mv_splat_height{},mv_splat_eyes{};
    ComPtr<ID3D12Resource> still_mask;
    UINT still_width{},still_height{},still_eyes{},still_age_parity{};
    std::vector<ComPtr<ID3D12Resource>> inflight_images;
    std::vector<std::shared_ptr<const void>> inflight_owners;
    std::shared_ptr<Worker> worker;
#if defined(_M_X64) || defined(__x86_64__)
    std::shared_ptr<rife_inproc::Engine> inproc;
#endif
    DXGI_FORMAT format{};int model{};bool legacy{};float scale{};UINT width{},height{},eyes{},proxy{};
    int active_anti_shimmer{};
    std::uint64_t id{identifiers.fetch_add(1)},luid{},value{},submitted{};
    bool configured{};
    HRESULT failure{S_OK};
    ~Impl(){
        bool safe=true;
        if(submitted && fence && fence->GetCompletedValue()<submitted){
            fence->SetEventOnCompletion(submitted,event.value);
            safe=WaitForSingleObject(event.value,30000)==WAIT_OBJECT_0 || FAILED(device->GetDeviceRemovedReason());
        }
#if defined(_M_X64) || defined(__x86_64__)
        if(configured && inproc)inproc->release(id);
#endif
        if(configured && worker)worker->request("{\"op\":\"release\",\"id\":"+std::to_string(id)+"}");
        // An unresponsive live GPU must retain objects referenced by its list.
        if(!safe){for(auto& b:buffers)b.Detach();mv_splat.Detach();still_mask.Detach();for(auto& image:inflight_images)image.Detach();heap.Detach();rtvs.Detach();for(auto& a:allocators)a.Detach();for(auto& l:lists)l.Detach();root.Detach();pack.Detach();clear_splat.Detach();splat_mv.Detach();build_still.Detach();dilate_still.Detach();coarse_still.Detach();reduce_still.Detach();unpack.Detach();fence.Detach();interop_fence.Detach();}
    }
    D3D12_CPU_DESCRIPTOR_HANDLE cpu(UINT i){auto h=heap->GetCPUDescriptorHandleForHeapStart();h.ptr+=i*device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);return h;}
    D3D12_GPU_DESCRIPTOR_HANDLE gpu(UINT i){auto h=heap->GetGPUDescriptorHandleForHeapStart();h.ptr+=i*device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);return h;}
    void wait_submitted(){
        if(submitted && fence->GetCompletedValue()<submitted){
            check(fence->SetEventOnCompletion(submitted,event.value));
            if(WaitForSingleObject(event.value,30000)!=WAIT_OBJECT_0)throw HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        }
        check(device->GetDeviceRemovedReason());
    }
    void begin(bool compose=false){
        const auto i=compose?1U:0U;
        // Pack's allocator retired in its own receipt or the batch's last-pack
        // receipt on this same queue. Both also retire the preceding compose.
        check(allocators[i]->Reset());commands=lists[i].Get();
        check(commands->Reset(allocators[i].Get(),nullptr));
    }
    void execute(BridgeFlightLogger* diagnostic=nullptr,std::uint64_t fraction_eyes=0,bool compose=false,bool wait=true){
        const auto dimensions=(static_cast<std::uint64_t>(width)<<32)|height;
        rife_phase(diagnostic,compose?BridgeFlightOperation::rife_compose_execute:BridgeFlightOperation::rife_pack_execute,
            id,dimensions,fraction_eyes,[&]{
                check(commands->Close());ID3D12CommandList* list=commands;queue->ExecuteCommandLists(1,&list);
                submitted=++value;check(queue->Signal(fence.Get(),submitted));
            });
        if(!wait)return;
        rife_phase(diagnostic,compose?BridgeFlightOperation::rife_compose_wait:BridgeFlightOperation::rife_pack_wait,
            id,dimensions,fraction_eyes,[&]{
                wait_submitted();
            });
    }
    void size(UINT w,UINT h,UINT count){
        if(w==width&&h==height&&count==eyes&&configured)return;
        if(worker && worker->vulkan()){
            std::ostringstream prepare;prepare<<"{\"op\":\"prepare\",\"luid\":"<<luid<<",\"width\":"<<w<<",\"height\":"<<h<<",\"eyes\":"<<count<<'}';
            check(worker->request(prepare.str()));
        }
        // Reconfiguration must not release CUDA buffers/descriptors still read
        // by the last queued composition.
        wait_submitted();inflight_images.clear();
        if(configured){
#if defined(_M_X64) || defined(__x86_64__)
            if(inproc)check(inproc->release(id));
            else
#endif
            if(worker)check(worker->request("{\"op\":\"release\",\"id\":"+std::to_string(id)+"}"));
            configured=false;
        }
        for(auto& b:buffers)b.Reset();width=w;height=h;eyes=count;
        auto bytes=static_cast<UINT64>(w)*h*count*5*2;
        if(bytes>UINT_MAX*2ULL)throw E_INVALIDARG;
        D3D12_RESOURCE_DESC desc{};desc.Dimension=D3D12_RESOURCE_DIMENSION_BUFFER;desc.Width=bytes;
        desc.Height=1;desc.DepthOrArraySize=1;desc.MipLevels=1;desc.SampleDesc.Count=1;
        desc.Layout=D3D12_TEXTURE_LAYOUT_ROW_MAJOR;desc.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES properties{};properties.Type=D3D12_HEAP_TYPE_DEFAULT;
#if defined(_M_X64) || defined(__x86_64__)
        if(inproc){
            if(!interop_fence)check(device->CreateFence(0,D3D12_FENCE_FLAG_SHARED,IID_PPV_ARGS(&interop_fence)));
            std::array<rife_inproc::BankBufferImport,3> imports{};
            HANDLE sem_handle{};
            try{
                for(UINT i=0;i<3;++i){
                    const auto elements=static_cast<UINT64>(w)*h*count*(i==2?5:3);
                    desc.Width=elements*2;
                    check(device->CreateCommittedResource(&properties,D3D12_HEAP_FLAG_SHARED,&desc,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&buffers[i])));
                    HANDLE shared{};
                    check(device->CreateSharedHandle(buffers[i].Get(),nullptr,GENERIC_ALL,nullptr,&shared));
                    const auto allocation=device->GetResourceAllocationInfo(0,1,&desc);
                    imports[i]={shared,allocation.SizeInBytes,static_cast<std::size_t>(elements*2)};
                    D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};uav.Format=DXGI_FORMAT_R16_FLOAT;uav.ViewDimension=D3D12_UAV_DIMENSION_BUFFER;uav.Buffer.NumElements=static_cast<UINT>(elements);
                    for(UINT block=0;block<4;++block)device->CreateUnorderedAccessView(buffers[i].Get(),nullptr,&uav,cpu(block*kRifeDescriptorStride+6U+i));
                }
                check(device->CreateSharedHandle(interop_fence.Get(),nullptr,GENERIC_ALL,nullptr,&sem_handle));
            }catch(...){
                for(auto& imp:imports)if(imp.nt_handle){CloseHandle(imp.nt_handle);imp.nt_handle=nullptr;}
                if(sem_handle)CloseHandle(sem_handle);
                throw;
            }
            check(inproc->configure(id,static_cast<int>(w),static_cast<int>(h),static_cast<int>(count),imports,sem_handle));
            configured=true;
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Format=DXGI_FORMAT_R16_FLOAT;srv.ViewDimension=D3D12_SRV_DIMENSION_BUFFER;srv.Buffer.NumElements=w*h*count*5;
            for(UINT block=0;block<4;++block)device->CreateShaderResourceView(buffers[2].Get(),&srv,cpu(block*kRifeDescriptorStride+2U));
            return;
        }
#endif
        std::ostringstream message;message<<"{\"op\":\"configure\",\"optimize\":true,\"id\":"<<id<<",\"luid\":"<<luid<<",\"width\":"<<w<<",\"height\":"<<h<<",\"eyes\":"<<count<<",\"buffers\":[";
        // NT handles are duplicated only into our child, never inherited by
        // the game or exposed by name. CUDA closes them after importing.
        std::array<HANDLE,3> duplicate{};
        try{for(UINT i=0;i<3;++i){
            const auto elements=static_cast<UINT64>(w)*h*count*(i==2?5:3);
            desc.Width=elements*2;
            check(device->CreateCommittedResource(&properties,D3D12_HEAP_FLAG_SHARED,&desc,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&buffers[i])));
            Handle shared;check(device->CreateSharedHandle(buffers[i].Get(),nullptr,GENERIC_ALL,nullptr,&shared.value));
            if(!DuplicateHandle(GetCurrentProcess(),shared.value,worker->process(),&duplicate[i],0,FALSE,DUPLICATE_SAME_ACCESS))throw E_FAIL;
            auto allocation=device->GetResourceAllocationInfo(0,1,&desc);
            if(i)message<<',';message<<'['<<reinterpret_cast<std::uintptr_t>(duplicate[i])<<','<<allocation.SizeInBytes<<']';
            D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};uav.Format=DXGI_FORMAT_R16_FLOAT;uav.ViewDimension=D3D12_UAV_DIMENSION_BUFFER;uav.Buffer.NumElements=static_cast<UINT>(elements);
            for(UINT block=0;block<4;++block)device->CreateUnorderedAccessView(buffers[i].Get(),nullptr,&uav,cpu(block*kRifeDescriptorStride+6U+i));
        }}catch(...){
            for(auto hnd:duplicate)if(hnd){HANDLE local{};if(DuplicateHandle(worker->process(),hnd,GetCurrentProcess(),&local,0,FALSE,DUPLICATE_CLOSE_SOURCE))CloseHandle(local);}throw;
        }
        message<<"]}";check(worker->request(message.str()));configured=true;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Format=DXGI_FORMAT_R16_FLOAT;srv.ViewDimension=D3D12_SRV_DIMENSION_BUFFER;srv.Buffer.NumElements=w*h*count*5;
        for(UINT block=0;block<4;++block)device->CreateShaderResourceView(buffers[2].Get(),&srv,cpu(block*kRifeDescriptorStride+2U));
    }
    void release_mv_splat() noexcept {
        if(!mv_splat)return;
        mv_splat.Reset();mv_splat_width=mv_splat_height=mv_splat_eyes=0;
        const auto nsrv=null_splat_srv();const auto nuav=null_splat_uav();
        for(UINT block=2;block<4;++block){
            const UINT base=block*kRifeDescriptorStride;
            device->CreateShaderResourceView(nullptr,&nsrv,cpu(base+4U));
            device->CreateUnorderedAccessView(nullptr,nullptr,&nuav,cpu(base+9U));
        }
    }
    void ensure_mv_splat(UINT sw,UINT sh,UINT count){
        if(mv_splat && mv_splat_width==sw && mv_splat_height==sh && mv_splat_eyes==count)return;
        D3D12_RESOURCE_DESC d{};
        d.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width=sw;d.Height=sh;d.DepthOrArraySize=static_cast<UINT16>(count);d.MipLevels=1;
        d.Format=DXGI_FORMAT_R32_UINT;d.SampleDesc.Count=1;
        d.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_DEFAULT;
        ComPtr<ID3D12Resource> created;
        check(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&created)));
        mv_splat=std::move(created);mv_splat_width=sw;mv_splat_height=sh;mv_splat_eyes=count;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format=DXGI_FORMAT_R32_UINT;srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2DArray.MipLevels=1;srv.Texture2DArray.ArraySize=count;
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        uav.Format=DXGI_FORMAT_R32_UINT;uav.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        uav.Texture2DArray.ArraySize=count;
        for(UINT block=2;block<4;++block){
            const UINT base=block*kRifeDescriptorStride;
            device->CreateShaderResourceView(mv_splat.Get(),&srv,cpu(base+4U));
            device->CreateUnorderedAccessView(mv_splat.Get(),nullptr,&uav,cpu(base+9U));
        }
    }
    void release_still_mask() noexcept {
        if(!still_mask)return;
        still_mask.Reset();still_width=still_height=still_eyes=0;still_age_parity=0;
        const auto nsrv=null_still_srv();
        const auto nu0=null_still_uav(0),nu3=null_still_uav(3),nu4=null_still_uav(4);
        for(UINT block=2;block<4;++block){
            const UINT base=block*kRifeDescriptorStride;
            device->CreateShaderResourceView(nullptr,&nsrv,cpu(base+5U));
            device->CreateUnorderedAccessView(nullptr,nullptr,&nu0,cpu(base+10U));
            device->CreateUnorderedAccessView(nullptr,nullptr,&nu3,cpu(base+11U));
            device->CreateUnorderedAccessView(nullptr,nullptr,&nu4,cpu(base+12U));
        }
    }
    void ensure_still_mask(UINT sw,UINT sh,UINT count){
        if(sw<16U || sh<16U)throw E_INVALIDARG;
        sw=(sw+15U)&~15U;
        sh=(sh+15U)&~15U;
        if(still_mask && still_width==sw && still_height==sh && still_eyes==count)return;
        D3D12_RESOURCE_DESC d{};
        d.Dimension=D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width=sw;d.Height=sh;d.DepthOrArraySize=static_cast<UINT16>(count*kRifeStillSlices);d.MipLevels=5;
        d.Format=DXGI_FORMAT_R8_UINT;d.SampleDesc.Count=1;
        d.Flags=D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        D3D12_HEAP_PROPERTIES hp{};hp.Type=D3D12_HEAP_TYPE_DEFAULT;
        ComPtr<ID3D12Resource> created;
        check(device->CreateCommittedResource(&hp,D3D12_HEAP_FLAG_NONE,&d,D3D12_RESOURCE_STATE_COMMON,nullptr,IID_PPV_ARGS(&created)));
        still_mask=std::move(created);still_width=sw;still_height=sh;still_eyes=count;still_age_parity=0;
        const UINT slices=count*kRifeStillSlices;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format=DXGI_FORMAT_R8_UINT;srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2DArray.MipLevels=5;srv.Texture2DArray.ArraySize=slices;
        D3D12_UNORDERED_ACCESS_VIEW_DESC u0{},u3{},u4{};
        u0.Format=u3.Format=u4.Format=DXGI_FORMAT_R8_UINT;
        u0.ViewDimension=u3.ViewDimension=u4.ViewDimension=D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        u0.Texture2DArray.ArraySize=u3.Texture2DArray.ArraySize=u4.Texture2DArray.ArraySize=slices;
        u0.Texture2DArray.MipSlice=0;u3.Texture2DArray.MipSlice=3;u4.Texture2DArray.MipSlice=4;
        for(UINT block=2;block<4;++block){
            const UINT base=block*kRifeDescriptorStride;
            device->CreateShaderResourceView(still_mask.Get(),&srv,cpu(base+5U));
            device->CreateUnorderedAccessView(still_mask.Get(),nullptr,&u0,cpu(base+10U));
            device->CreateUnorderedAccessView(still_mask.Get(),nullptr,&u3,cpu(base+11U));
            device->CreateUnorderedAccessView(still_mask.Get(),nullptr,&u4,cpu(base+12U));
        }
    }
    static UINT pack_hud_flags(bool enabled,int strength,int margin,UINT parity,bool has_mv,UINT eye) noexcept {
        if(!enabled)return 0U;
        const UINT s=static_cast<UINT>(std::clamp(strength,0,100));
        const UINT m=static_cast<UINT>(std::clamp(margin,0,3));
        return 1U|(s<<1U)|(m<<8U)|((parity&1U)<<10U)|(has_mv?(1U<<11U):0U)|((eye&3U)<<12U);
    }
    void dispatch_still_mask(
        const D3D12_RESOURCE_DESC& desc,
        std::span<const D3D12ReprojectionView> av,
        std::span<const D3D12ReprojectionView> bv,
        std::span<const D3D12ReprojectionView> ref_views,
        std::span<const std::array<float,4>> ref_ar,
        std::span<const std::array<float,4>> ref_br,
        std::span<const D3D12Rife::MotionGuide> guides,
        bool bind_guides,int hud_strength,int hud_margin) {
        const UINT sw=still_width,sh=still_height;
        const UINT sdims=(sh<<16U)|(sw&0xFFFFU);
        auto smb=barrier(still_mask.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        commands->ResourceBarrier(1,&smb);
        commands->SetComputeRootSignature(root.Get());
        D3D12_RESOURCE_BARRIER uav_b{};uav_b.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;uav_b.UAV.pResource=still_mask.Get();

        // 1. BuildStillMask (half-res per eye ROI)
        commands->SetPipelineState(build_still.Get());
        for(UINT eye=0;eye<eyes;++eye){
            const auto r=rect_of(bv[eye],desc);
            const UINT min_hx=r.offset_x/2U,min_hy=r.offset_y/2U;
            const UINT max_hx=(r.offset_x+r.width+1U)/2U;
            const UINT max_hy=(r.offset_y+r.height+1U)/2U;
            if(max_hx<=min_hx || max_hy<=min_hy)continue;
            const D3D12Rife::MotionGuide* eg=(bind_guides && eye<guides.size() && guides[eye].resource)?&guides[eye]:nullptr;
            const std::array<float,4> q_b_to_a=quat_mul(ref_ar[eye],quat_conj(ref_br[eye]));
            const std::array<float,4> q_b_to_ref=quat_conj(ref_br[eye]);
            auto c=params(bv[eye],ref_views[eye],desc,q_b_to_a,eye,0,0.5F,eg,0,0,eye,0,false,q_b_to_ref,
                pack_hud_flags(true,hud_strength,hud_margin,still_age_parity,eg!=nullptr,eye),sdims);
            c.offset=eye*width*height*5U;
            c.fov_a=tangents(av[eye].fov);
            c.reserved=av[eye].array_slice==UINT_MAX?eye:av[eye].array_slice;
            commands->SetComputeRootDescriptorTable(1,gpu((2U+eye)*kRifeDescriptorStride));
            commands->SetComputeRoot32BitConstants(0,kRifeRootConstantCount,&c,0);
            commands->Dispatch((max_hx-min_hx+7U)/8U,(max_hy-min_hy+7U)/8U,1U);
        }
        commands->ResourceBarrier(1,&uav_b);

        // 2. DilateStillMask (inner hold + outer Exclude ring + Mip 3 tiles)
        commands->SetPipelineState(dilate_still.Get());
        for(UINT eye=0;eye<eyes;++eye){
            auto c=params(bv[eye],ref_views[eye],desc,{0,0,0,1},eye,0,0.5F,nullptr,0,0,eye,0,false,{0,0,0,1},
                pack_hud_flags(true,hud_strength,hud_margin,still_age_parity,false,eye),sdims);
            commands->SetComputeRootDescriptorTable(1,gpu((2U+eye)*kRifeDescriptorStride));
            commands->SetComputeRoot32BitConstants(0,kRifeRootConstantCount,&c,0);
            commands->Dispatch((sw+7U)/8U,(sh+7U)/8U,1U);
        }
        commands->ResourceBarrier(1,&uav_b);

        // 3. BuildStillMaskCoarse (Mip 3 -> Mip 4 exact/dil3/dil5)
        const UINT m4w=(sw+15U)>>4U,m4h=(sh+15U)>>4U;
        commands->SetPipelineState(coarse_still.Get());
        for(UINT eye=0;eye<eyes;++eye){
            auto c=params(bv[eye],ref_views[eye],desc,{0,0,0,1},eye,0,0.5F,nullptr,0,0,eye,0,false,{0,0,0,1},
                pack_hud_flags(true,hud_strength,hud_margin,still_age_parity,false,eye),sdims);
            commands->SetComputeRootDescriptorTable(1,gpu((2U+eye)*kRifeDescriptorStride));
            commands->SetComputeRoot32BitConstants(0,kRifeRootConstantCount,&c,0);
            commands->Dispatch((m4w+7U)/8U,(m4h+7U)/8U,1U);
        }
        commands->ResourceBarrier(1,&uav_b);

        // 4. ReduceStillMaskGlobal (Mip 4 -> single global OR texel at (0,0,base+3))
        commands->SetPipelineState(reduce_still.Get());
        for(UINT eye=0;eye<eyes;++eye){
            auto c=params(bv[eye],ref_views[eye],desc,{0,0,0,1},eye,0,0.5F,nullptr,0,0,eye,0,false,{0,0,0,1},
                pack_hud_flags(true,hud_strength,hud_margin,still_age_parity,false,eye),sdims);
            commands->SetComputeRootDescriptorTable(1,gpu((2U+eye)*kRifeDescriptorStride));
            commands->SetComputeRoot32BitConstants(0,kRifeRootConstantCount,&c,0);
            commands->Dispatch(1U,1U,1U);
        }
        smb=barrier(still_mask.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        commands->ResourceBarrier(1,&smb);
        still_age_parity^=1U;
    }
    Params params(const D3D12ReprojectionView& view,const D3D12ReprojectionView& target,const D3D12_RESOURCE_DESC& desc,const std::array<float,4>& rotation,UINT eye,int anti_shimmer,float fraction,const D3D12Rife::MotionGuide* guide=nullptr,UINT sw=0,UINT sh=0,UINT seye=0,UINT smvorg=0,bool retime=false,const std::array<float,4>& ref_rot={0.0F,0.0F,0.0F,1.0F},UINT hud_flags=0,UINT still_dims=0){
        auto rect=rect_of(view,desc);
        const bool have_guide=guide && guide->resource;
        const bool guided=anti_shimmer>=2 && have_guide;
        const UINT frac16=static_cast<UINT>(std::lround(std::clamp(fraction,0.0F,1.0F)*65535.0F));
        const UINT flags=(proxy&3U)|(anti_shimmer>0?4U:0U)|(guided?8U:0U)|(retime?16U:0U)|(frac16<<16U);
        Params out{rotation,tangents(view.fov),tangents(target.fov),
            {float(rect.offset_x),float(rect.offset_y),float(rect.width),float(rect.height)},width,height,
            view.array_slice==UINT_MAX?eye:view.array_slice,eye*width*height*3,static_cast<UINT>(desc.Width),desc.Height,flags,0,
            {},{},{},{},{},{},sw,sh,seye,smvorg,ref_rot,hud_flags,still_dims};
        if(have_guide){
            out.mv_output_rect=guide->output_rect;
            out.mv_sample_rect=guide->sample_rect;
            out.mv_scale=guide->scale;
            out.mv_jitter_delta=guide->jitter_delta;
        }
        return out;
    }
};
void set_rife_anti_shimmer(int mode) noexcept {
    g_rife_anti_shimmer.store(std::clamp(mode,0,2),std::memory_order_relaxed);
}
int rife_anti_shimmer_mode() noexcept {
    return g_rife_anti_shimmer.load(std::memory_order_relaxed);
}
D3D12Rife::D3D12Rife()=default;D3D12Rife::~D3D12Rife()=default;
HRESULT D3D12Rife::initialize(ID3D12Device* device,ID3D12CommandQueue* queue,DXGI_FORMAT format,int model,float scale,bool legacy)noexcept{
    try{
        if(!device||!queue||model<0||model>4||scale<=0||scale>1)return E_INVALIDARG;
        auto p=std::make_unique<Impl>();p->device=device;p->queue=queue;p->format=format;p->model=model;p->scale=scale;
        auto luid=device->GetAdapterLuid();std::memcpy(&p->luid,&luid,sizeof(luid));
        p->legacy=legacy;
        const bool native=!legacy && rendering_gpu_vendor()==0x10de;
        if(native)p->model=3;
#if defined(_M_X64) || defined(__x86_64__)
        if(native && use_inproc_airframe()){
            p->inproc=rife_inproc::engine_for(runtime_path(true),p->luid);
        }else
#endif
        {
            p->worker=worker_for(p->luid,native);
            if(p->worker->vulkan() && model!=3)return E_NOTIMPL; // Radeon starts with validated RIFE4.4 only.
        }
        p->proxy=format==DXGI_FORMAT_R16G16B16A16_FLOAT||format==DXGI_FORMAT_R32G32B32A32_FLOAT?1:
            format==DXGI_FORMAT_R8G8B8A8_UNORM_SRGB||format==DXGI_FORMAT_B8G8R8A8_UNORM_SRGB?2:0;
        D3D12_DESCRIPTOR_RANGE ranges[2]{};
        ranges[0]={D3D12_DESCRIPTOR_RANGE_TYPE_SRV,6,0,0,0};ranges[1]={D3D12_DESCRIPTOR_RANGE_TYPE_UAV,7,0,0,6};
        D3D12_ROOT_PARAMETER parameters[2]{};parameters[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;parameters[0].Constants={0,0,kRifeRootConstantCount};
        parameters[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;parameters[1].DescriptorTable={2,ranges};
        D3D12_STATIC_SAMPLER_DESC sampler{};sampler.Filter=D3D12_FILTER_MIN_MAG_MIP_LINEAR;sampler.AddressU=sampler.AddressV=sampler.AddressW=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxLOD=D3D12_FLOAT32_MAX;sampler.ShaderVisibility=D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC signature{2,parameters,1,&sampler,D3D12_ROOT_SIGNATURE_FLAG_NONE};ComPtr<ID3DBlob> blob,error;
        check(D3D12SerializeRootSignature(&signature,D3D_ROOT_SIGNATURE_VERSION_1,&blob,&error));
        check(device->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&p->root)));
        D3D12_COMPUTE_PIPELINE_STATE_DESC compute{};compute.pRootSignature=p->root.Get();compute.CS={g_xrfg_rife_pack_shader,sizeof(g_xrfg_rife_pack_shader)};
        check(device->CreateComputePipelineState(&compute,IID_PPV_ARGS(&p->pack)));
        compute.CS={g_xrfg_rife_clear_splat_shader,sizeof(g_xrfg_rife_clear_splat_shader)};
        check(device->CreateComputePipelineState(&compute,IID_PPV_ARGS(&p->clear_splat)));
        compute.CS={g_xrfg_rife_splat_mv_shader,sizeof(g_xrfg_rife_splat_mv_shader)};
        check(device->CreateComputePipelineState(&compute,IID_PPV_ARGS(&p->splat_mv)));
        compute.CS={g_xrfg_rife_build_still_mask_shader,sizeof(g_xrfg_rife_build_still_mask_shader)};
        check(device->CreateComputePipelineState(&compute,IID_PPV_ARGS(&p->build_still)));
        compute.CS={g_xrfg_rife_dilate_still_mask_shader,sizeof(g_xrfg_rife_dilate_still_mask_shader)};
        check(device->CreateComputePipelineState(&compute,IID_PPV_ARGS(&p->dilate_still)));
        compute.CS={g_xrfg_rife_coarse_still_mask_shader,sizeof(g_xrfg_rife_coarse_still_mask_shader)};
        check(device->CreateComputePipelineState(&compute,IID_PPV_ARGS(&p->coarse_still)));
        compute.CS={g_xrfg_rife_reduce_still_mask_shader,sizeof(g_xrfg_rife_reduce_still_mask_shader)};
        check(device->CreateComputePipelineState(&compute,IID_PPV_ARGS(&p->reduce_still)));
        D3D12_GRAPHICS_PIPELINE_STATE_DESC graphics{};graphics.pRootSignature=p->root.Get();
        graphics.VS={g_xrfg_rife_vertex_shader,sizeof(g_xrfg_rife_vertex_shader)};graphics.PS={g_xrfg_rife_unpack_shader,sizeof(g_xrfg_rife_unpack_shader)};
        graphics.BlendState.RenderTarget[0].RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
        graphics.SampleMask=UINT_MAX;graphics.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;graphics.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;graphics.RasterizerState.DepthClipEnable=TRUE;
        graphics.DepthStencilState.DepthEnable=FALSE;graphics.DepthStencilState.StencilEnable=FALSE;graphics.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        graphics.NumRenderTargets=1;graphics.RTVFormats[0]=format;graphics.SampleDesc.Count=1;
        check(device->CreateGraphicsPipelineState(&graphics,IID_PPV_ARGS(&p->unpack)));
        D3D12_DESCRIPTOR_HEAP_DESC heap{};heap.Type=D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;heap.NumDescriptors=kRifeDescriptorStride*4U;heap.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        check(device->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&p->heap)));
        const auto null_mv=null_motion_srv();
        const auto null_ssrv=null_splat_srv();
        const auto null_suav=null_splat_uav();
        const auto null_stsrv=null_still_srv();
        const auto null_stu0=null_still_uav(0),null_stu3=null_still_uav(3),null_stu4=null_still_uav(4);
        for(UINT block=0;block<4;++block){
            const UINT base=block*kRifeDescriptorStride;
            device->CreateShaderResourceView(nullptr,&null_mv,p->cpu(base+3U));
            device->CreateShaderResourceView(nullptr,&null_ssrv,p->cpu(base+4U));
            device->CreateShaderResourceView(nullptr,&null_stsrv,p->cpu(base+5U));
            device->CreateUnorderedAccessView(nullptr,nullptr,&null_suav,p->cpu(base+9U));
            device->CreateUnorderedAccessView(nullptr,nullptr,&null_stu0,p->cpu(base+10U));
            device->CreateUnorderedAccessView(nullptr,nullptr,&null_stu3,p->cpu(base+11U));
            device->CreateUnorderedAccessView(nullptr,nullptr,&null_stu4,p->cpu(base+12U));
        }
        heap.Type=D3D12_DESCRIPTOR_HEAP_TYPE_RTV;heap.NumDescriptors=10;heap.Flags=D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        check(device->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&p->rtvs)));
        for(UINT i=0;i<2;++i){
            check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&p->allocators[i])));
            check(device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,p->allocators[i].Get(),nullptr,IID_PPV_ARGS(&p->lists[i])));
            check(p->lists[i]->Close());
        }
        check(device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&p->fence)));p->event.value=CreateEventW(nullptr,FALSE,FALSE,nullptr);if(!p->event.value)throw E_FAIL;
        impl_=std::move(p);return S_OK;
    }catch(HRESULT hr){return hr;}catch(...){return E_FAIL;}
}
HRESULT D3D12Rife::generate(ID3D12Resource* a,ID3D12Resource* b,ID3D12Resource* out,
    std::span<const D3D12ReprojectionView> av,std::span<const D3D12ReprojectionView> bv,std::span<const D3D12ReprojectionView> tv,
    std::span<const std::array<float,4>> ar,std::span<const std::array<float,4>> br,D3D12_RESOURCE_STATES output_state,float fraction,Timing timing,Completion completion,
    std::span<const MotionGuide> guides,std::shared_ptr<const void> guide_owner)noexcept{
    return generate_impl(a,b,out,av,bv,tv,ar,br,output_state,fraction,timing,completion,0,guides,std::move(guide_owner));
}
HRESULT D3D12Rife::generate_impl(ID3D12Resource* a,ID3D12Resource* b,ID3D12Resource* out,
    std::span<const D3D12ReprojectionView> av,std::span<const D3D12ReprojectionView> bv,std::span<const D3D12ReprojectionView> tv,
    std::span<const std::array<float,4>> ar,std::span<const std::array<float,4>> br,D3D12_RESOURCE_STATES output_state,float fraction,Timing timing,Completion completion,unsigned stage,
    std::span<const MotionGuide> guides,std::shared_ptr<const void> guide_owner)noexcept{
    try{
        if(!impl_||!a||!b||!out||av.empty()||av.size()>2||av.size()!=bv.size()||av.size()!=tv.size()||ar.size()!=tv.size()||br.size()!=tv.size())return E_INVALIDARG;
        auto& p=*impl_;if(FAILED(p.failure))return p.failure;const auto desc=b->GetDesc();const auto roi=rect_of(bv[0],desc);
        const UINT raw_w=std::max(32U,static_cast<UINT>(std::ceil(roi.width*p.scale))),raw_h=std::max(32U,static_cast<UINT>(std::ceil(roi.height*p.scale)));
        // Vulkan tensors have aligned planar channel strides. Use the same
        // 32-pixel graph alignment in the offline compiler and shared buffers.
        const bool is_vulkan=p.worker && p.worker->vulkan();
        const UINT w=is_vulkan?(raw_w+31)/32*32:raw_w,h=is_vulkan?(raw_h+31)/32*32:raw_h;
        p.size(w,h,static_cast<UINT>(av.size()));
#if defined(_M_X64) || defined(__x86_64__)
        const bool is_inproc=p.inproc!=nullptr;
#else
        constexpr bool is_inproc=false;
#endif
        if(is_inproc && stage!=2){
            // Drain any prior frame's deferred compose before reusing
            // allocators, descriptors, or shared buffers. Usually 0 us.
            p.wait_submitted();
            p.inflight_images.clear();
            p.inflight_owners.clear();
            if(rife_anti_shimmer_mode()<2)p.release_mv_splat();
            if(!hybrid_hud_fix_enabled())p.release_still_mask();
        }
        // Keep the preceding deferred output and the current transaction alive
        // until pack's receipt proves the preceding compose has retired.
        if(stage!=2)for(auto* image:{a,b,out})p.inflight_images.emplace_back(image);
        auto& flight=bridge_flight_logger();
        auto* diagnostic=flight.enabled()?&flight:nullptr;
        std::uint64_t fraction_eyes=0;
        if(diagnostic){std::uint32_t bits{};std::memcpy(&bits,&fraction,sizeof(bits));fraction_eyes=(static_cast<std::uint64_t>(p.eyes)<<32)|bits;}
        const auto mark=[&](UINT query){if(timing.queries)p.commands->EndQuery(timing.queries,D3D12_QUERY_TYPE_TIMESTAMP,timing.base+query);};
        if(stage!=2){
        if(stage==0)p.active_anti_shimmer=rife_anti_shimmer_mode();
        p.begin();if(timing.first){mark(0);mark(5);}
        if(timing.input_queries)p.commands->EndQuery(timing.input_queries,D3D12_QUERY_TYPE_TIMESTAMP,4);
        // The validated target layout is disjoint. A complete union needs no
        // preliminary B copy; cropped/packed subrects preserve B outside it.
        std::uint64_t covered=0;
        for(const auto& view:tv){const auto rect=rect_of(view,desc);covered+=static_cast<std::uint64_t>(rect.width)*rect.height;}
        if(covered!=desc.Width*desc.Height*desc.DepthOrArraySize){
            auto bs=barrier(b,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE);
            auto os=barrier(out,output_state,D3D12_RESOURCE_STATE_COPY_DEST);
            p.commands->ResourceBarrier(1,&bs);p.commands->ResourceBarrier(1,&os);p.commands->CopyResource(out,b);
            bs=barrier(b,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON);os=barrier(out,D3D12_RESOURCE_STATE_COPY_DEST,output_state);
            p.commands->ResourceBarrier(1,&bs);p.commands->ResourceBarrier(1,&os);
        }
        p.commands->SetPipelineState(p.pack.Get());p.commands->SetComputeRootSignature(p.root.Get());
        ID3D12DescriptorHeap* pack_heaps[]{p.heap.Get()};p.commands->SetDescriptorHeaps(1,pack_heaps);
        auto before_a=barrier(a,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        p.commands->ResourceBarrier(1,&before_a);
        if(b!=a){
            auto before_b=barrier(b,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            p.commands->ResourceBarrier(1,&before_b);
        }
        for(unsigned source_index=0;source_index<2;++source_index){
            const UINT base=source_index*kRifeDescriptorStride;
            auto resource=source_index?b:a;auto peer=source_index?a:b;
            const auto d=resource->GetDesc();const auto peer_d=peer->GetDesc();
            auto views=source_index?bv:av;auto peer_views=source_index?av:bv;
            auto rotations=source_index?br:ar;auto peer_rotations=source_index?ar:br;
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};srv.Format=p.format;srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;srv.Texture2DArray.MipLevels=1;srv.Texture2DArray.ArraySize=d.DepthOrArraySize;
            p.device->CreateShaderResourceView(resource,&srv,p.cpu(base));
            D3D12_SHADER_RESOURCE_VIEW_DESC peer_srv=srv;peer_srv.Texture2DArray.ArraySize=peer_d.DepthOrArraySize;
            p.device->CreateShaderResourceView(peer,&peer_srv,p.cpu(base+1));
            auto input=barrier(p.buffers[source_index].Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);p.commands->ResourceBarrier(1,&input);
            // Each immutable table survives the whole combined A/B pack.
            D3D12_UNORDERED_ACCESS_VIEW_DESC selected{};selected.Format=DXGI_FORMAT_R16_FLOAT;
            selected.ViewDimension=D3D12_UAV_DIMENSION_BUFFER;selected.Buffer.NumElements=w*h*p.eyes*3;
            p.device->CreateUnorderedAccessView(p.buffers[source_index].Get(),nullptr,&selected,p.cpu(base+6U));
            p.commands->SetComputeRootDescriptorTable(1,p.gpu(base));
            for(UINT eye=0;eye<p.eyes;++eye){
                auto constants=p.params(views[eye],tv[eye],d,rotations[eye],eye,p.active_anti_shimmer,fraction);
                constants.rotation_a=peer_rotations[eye];
                constants.fov_a=tangents(peer_views[eye].fov);
                constants.reserved=peer_views[eye].array_slice==UINT_MAX?eye:peer_views[eye].array_slice;
                p.commands->SetComputeRoot32BitConstants(0,kRifeRootConstantCount,&constants,0);
                p.commands->Dispatch((w+7)/8,(h+7)/8,1);
            }
            input=barrier(p.buffers[source_index].Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COMMON);
            p.commands->ResourceBarrier(1,&input);
        }
        auto after_a=barrier(a,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
        p.commands->ResourceBarrier(1,&after_a);
        if(b!=a){
            auto after_b=barrier(b,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
            p.commands->ResourceBarrier(1,&after_b);
        }
        if(timing.first)mark(1);
        if(timing.input_queries)p.commands->EndQuery(timing.input_queries,D3D12_QUERY_TYPE_TIMESTAMP,5);
        p.execute(diagnostic,fraction_eyes,false,!is_inproc && stage!=1);
        if(stage==1)return S_OK;
        }
        p.inflight_images={a,b,out};
        p.inflight_owners.clear();
        bool use_guides=p.active_anti_shimmer>=2 && guides.size()>=p.eyes;
        bool use_hud=hybrid_hud_fix_enabled();
        const int hud_str=hybrid_hud_strength();
        const int hud_mrg=hybrid_hud_margin();
        UINT splat_w=0,splat_h=0;
        if(use_guides){
            splat_w=std::clamp((roi.width+2U)/3U,64U,1664U);
            splat_h=std::clamp((roi.height+2U)/3U,64U,1664U);
            try{
                p.ensure_mv_splat(splat_w,splat_h,p.eyes);
            }catch(...){
                use_guides=false;splat_w=splat_h=0;
            }
        }
        if(use_hud){
            const UINT sm_w=static_cast<UINT>((desc.Width+1U)/2U);
            const UINT sm_h=(desc.Height+1U)/2U;
            try{
                p.ensure_still_mask(sm_w,sm_h,p.eyes);
            }catch(...){
                use_hud=false;
            }
        }
        const bool bind_guides=(use_guides || use_hud) && guides.size()>=p.eyes;
        if(bind_guides){
            if(guide_owner)p.inflight_owners.push_back(std::move(guide_owner));
            for(UINT eye=0;eye<p.eyes;++eye)if(guides[eye].resource)p.inflight_images.emplace_back(guides[eye].resource);
        }
        if(use_guides && p.mv_splat)p.inflight_images.emplace_back(p.mv_splat);
        if(use_hud && p.still_mask)p.inflight_images.emplace_back(p.still_mask);
        std::int32_t backend_flags{};
        const auto dimensions=(static_cast<std::uint64_t>(w)<<32)|h;
        if(stage==0){
#if defined(_M_X64) || defined(__x86_64__)
            if(p.inproc){
                const auto pack_signal=++p.interop_value;
                check(p.queue->Signal(p.interop_fence.Get(),pack_signal));
                const auto cuda_signal=++p.interop_value;
                rife_phase(diagnostic,BridgeFlightOperation::rife_infer,p.id,dimensions,fraction_eyes,[&]{
                    check(p.inproc->infer(p.id,p.model,fraction,pack_signal,cuda_signal,diagnostic?&backend_flags:nullptr));
                });
                if(diagnostic)diagnostic->event(BridgeFlightOperation::rife_backend,
                    backend_flags,p.id,dimensions,fraction_eyes);
                check(p.queue->Wait(p.interop_fence.Get(),cuda_signal));
            }else
#endif
            {
                rife_phase(diagnostic,BridgeFlightOperation::rife_infer,p.id,dimensions,fraction_eyes,[&]{
                    check(p.worker->request("{\"op\":\"infer\",\"id\":"+std::to_string(p.id)+",\"model\":"+std::to_string(p.model)+",\"fraction\":"+std::to_string(fraction)+"}",diagnostic?&backend_flags:nullptr));
                });
                if(diagnostic)diagnostic->event(BridgeFlightOperation::rife_backend,
                    backend_flags,p.id,dimensions,fraction_eyes);
            }
        }
        // Restore full-resolution A/B descriptors and per-eye optional MV guides
        // in blocks 2 & 3 (slots 14..27) after both reduced-input packs have retired.
        const auto null_mv=null_motion_srv();
        for(UINT eye=0;eye<p.eyes;++eye){
            const UINT base=(2U+eye)*kRifeDescriptorStride;
            for(UINT source_index=0;source_index<2;++source_index){
                auto* resource=source_index?b:a;const auto description=resource->GetDesc();
                D3D12_SHADER_RESOURCE_VIEW_DESC srv{};srv.Format=p.format;srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;srv.Texture2DArray.MipLevels=1;srv.Texture2DArray.ArraySize=description.DepthOrArraySize;
                p.device->CreateShaderResourceView(resource,&srv,p.cpu(base+source_index));
            }
            if(bind_guides && guides[eye].resource && guides[eye].format!=DXGI_FORMAT_UNKNOWN){
                D3D12_SHADER_RESOURCE_VIEW_DESC mv_srv{};
                mv_srv.Format=guides[eye].format;
                mv_srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                mv_srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                mv_srv.Texture2DArray.MostDetailedMip=0;
                mv_srv.Texture2DArray.MipLevels=1;
                mv_srv.Texture2DArray.FirstArraySlice=guides[eye].array_slice;
                mv_srv.Texture2DArray.ArraySize=1;
                p.device->CreateShaderResourceView(guides[eye].resource,&mv_srv,p.cpu(base+3));
            }else{
                p.device->CreateShaderResourceView(nullptr,&null_mv,p.cpu(base+3));
            }
        }
        // Pack's fence also retires the preceding compose before descriptor
        // slots 26..51, its list/allocator or the shared CUDA output are reused.
        p.begin(true);if(timing.last){mark(2);mark(3);}
        constexpr D3D12_RESOURCE_STATES kAllReadState=
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE|D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        auto output=barrier(out,output_state,D3D12_RESOURCE_STATE_RENDER_TARGET);
        auto result=barrier(p.buffers[2].Get(),D3D12_RESOURCE_STATE_COMMON,kAllReadState);
        auto alpha=barrier(b,D3D12_RESOURCE_STATE_COMMON,kAllReadState);p.commands->ResourceBarrier(1,&alpha);
        if(b!=a){auto peer=barrier(a,D3D12_RESOURCE_STATE_COMMON,kAllReadState);p.commands->ResourceBarrier(1,&peer);}
        if(output_state!=D3D12_RESOURCE_STATE_RENDER_TARGET)p.commands->ResourceBarrier(1,&output);
        p.commands->ResourceBarrier(1,&result);
        std::array<std::pair<ID3D12Resource*,D3D12_RESOURCE_STATES>,2> mv_barriers{};
        UINT mv_barrier_count=0;
        ID3D12DescriptorHeap* heaps[]{p.heap.Get()};
        p.commands->SetDescriptorHeaps(1,heaps);
        if(bind_guides){
            for(UINT eye=0;eye<p.eyes;++eye){
                auto* res=guides[eye].resource;
                const auto st=guides[eye].resource_state;
                if(!res || st==kAllReadState)continue;
                bool dup=false;
                for(UINT j=0;j<mv_barrier_count;++j)if(mv_barriers[j].first==res){dup=true;break;}
                if(!dup)mv_barriers[mv_barrier_count++]={res,st};
            }
            for(UINT j=0;j<mv_barrier_count;++j){
                auto mb=barrier(mv_barriers[j].first,mv_barriers[j].second,kAllReadState);
                p.commands->ResourceBarrier(1,&mb);
            }
        }
        if(use_hud){
            p.dispatch_still_mask(desc,av,bv,tv,ar,br,guides,bind_guides,hud_str,hud_mrg);
        }
        if(use_guides){
            auto sb=barrier(p.mv_splat.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            p.commands->ResourceBarrier(1,&sb);
            p.commands->SetComputeRootSignature(p.root.Get());
            p.commands->SetPipelineState(p.clear_splat.Get());
            for(UINT eye=0;eye<p.eyes;++eye){
                p.commands->SetComputeRootDescriptorTable(1,p.gpu((2U+eye)*kRifeDescriptorStride));
                auto constants=p.params(bv[eye],tv[eye],desc,br[eye],eye,p.active_anti_shimmer,fraction,&guides[eye],splat_w,splat_h,eye,0U);
                p.commands->SetComputeRoot32BitConstants(0,kRifeRootConstantCount,&constants,0);
                p.commands->Dispatch((splat_w+7U)/8U,(splat_h+7U)/8U,1U);
            }
            D3D12_RESOURCE_BARRIER uav_b{};uav_b.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;uav_b.UAV.pResource=p.mv_splat.Get();
            p.commands->ResourceBarrier(1,&uav_b);
            p.commands->SetPipelineState(p.splat_mv.Get());
            for(UINT eye=0;eye<p.eyes;++eye){
                if(!guides[eye].resource)continue;
                const auto src_r=rect_of(bv[eye],desc);
                const auto& out_r=guides[eye].output_rect;
                const auto& smp_r=guides[eye].sample_rect;
                const float ow=std::max(out_r[2],1.0F),oh=std::max(out_r[3],1.0F);
                const float u0=std::clamp((float(src_r.offset_x)-out_r[0])/ow,0.0F,1.0F);
                const float u1=std::clamp((float(src_r.offset_x+src_r.width)-out_r[0])/ow,0.0F,1.0F);
                const float v0=std::clamp((float(src_r.offset_y)-out_r[1])/oh,0.0F,1.0F);
                const float v1=std::clamp((float(src_r.offset_y+src_r.height)-out_r[1])/oh,0.0F,1.0F);
                const int min_x=std::max(int(std::floor(smp_r[0])),int(std::floor(smp_r[0]+u0*smp_r[2])));
                const int min_y=std::max(int(std::floor(smp_r[1])),int(std::floor(smp_r[1]+v0*smp_r[3])));
                const int max_x=std::min(int(std::ceil(smp_r[0]+smp_r[2])),int(std::ceil(smp_r[0]+u1*smp_r[2])));
                const int max_y=std::min(int(std::ceil(smp_r[1]+smp_r[3])),int(std::ceil(smp_r[1]+v1*smp_r[3])));
                if(max_x<=min_x || max_y<=min_y)continue;
                const UINT box_w=static_cast<UINT>(max_x-min_x);
                const UINT box_h=static_cast<UINT>(max_y-min_y);
                const UINT origin=(static_cast<UINT>(std::max(min_y,0))<<16U)|(static_cast<UINT>(std::max(min_x,0))&0xFFFFU);
                p.commands->SetComputeRootDescriptorTable(1,p.gpu((2U+eye)*kRifeDescriptorStride));
                auto constants=p.params(bv[eye],tv[eye],desc,br[eye],eye,p.active_anti_shimmer,fraction,&guides[eye],splat_w,splat_h,eye,origin);
                constants.rotation_a=ar[eye];constants.fov_a=tangents(av[eye].fov);
                constants.reserved=av[eye].array_slice==UINT_MAX?eye:av[eye].array_slice;
                p.commands->SetComputeRoot32BitConstants(0,kRifeRootConstantCount,&constants,0);
                p.commands->Dispatch(((box_w+1U)/2U+7U)/8U,((box_h+1U)/2U+7U)/8U,1U);
            }
            sb=barrier(p.mv_splat.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            p.commands->ResourceBarrier(1,&sb);
        }
        p.commands->SetPipelineState(p.unpack.Get());p.commands->SetGraphicsRootSignature(p.root.Get());
        p.commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        for(UINT eye=0;eye<p.eyes;++eye){
            const auto r=rect_of(tv[eye],desc);const auto slice=tv[eye].array_slice==UINT_MAX?eye:tv[eye].array_slice;
            D3D12_RENDER_TARGET_VIEW_DESC rtv{};rtv.Format=p.format;rtv.ViewDimension=D3D12_RTV_DIMENSION_TEXTURE2DARRAY;rtv.Texture2DArray.FirstArraySlice=slice;rtv.Texture2DArray.ArraySize=1;
            auto handle=p.rtvs->GetCPUDescriptorHandleForHeapStart();handle.ptr+=eye*p.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            p.device->CreateRenderTargetView(out,&rtv,handle);p.commands->OMSetRenderTargets(1,&handle,FALSE,nullptr);
            D3D12_VIEWPORT viewport{float(r.offset_x),float(r.offset_y),float(r.width),float(r.height),0,1};D3D12_RECT scissor{LONG(r.offset_x),LONG(r.offset_y),LONG(r.offset_x+r.width),LONG(r.offset_y+r.height)};
            p.commands->RSSetViewports(1,&viewport);p.commands->RSSetScissorRects(1,&scissor);
            p.commands->SetGraphicsRootDescriptorTable(1,p.gpu((2U+eye)*kRifeDescriptorStride));
            const MotionGuide* eye_guide=(use_guides && guides[eye].resource)?&guides[eye]:nullptr;
            const UINT sdims=use_hud?((p.still_height<<16U)|(p.still_width&0xFFFFU)):0U;
            auto constants=p.params(bv[eye],tv[eye],desc,br[eye],eye,p.active_anti_shimmer,fraction,eye_guide,splat_w,splat_h,eye,0U,false,{0.0F,0.0F,0.0F,1.0F},
                Impl::pack_hud_flags(use_hud,hud_str,hud_mrg,0U,false,eye),sdims);
            constants.offset=eye*w*h*5;constants.rotation_a=ar[eye];constants.fov_a=tangents(av[eye].fov);constants.reserved=av[eye].array_slice==UINT_MAX?eye:av[eye].array_slice;
            p.commands->SetGraphicsRoot32BitConstants(0,kRifeRootConstantCount,&constants,0);p.commands->DrawInstanced(3,1,0,0);
        }
        if(use_guides){
            auto sb=barrier(p.mv_splat.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
            p.commands->ResourceBarrier(1,&sb);
        }
        if(use_hud){
            auto smb=barrier(p.still_mask.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
            p.commands->ResourceBarrier(1,&smb);
        }
        for(UINT j=0;j<mv_barrier_count;++j){
            auto mb=barrier(mv_barriers[j].first,kAllReadState,mv_barriers[j].second);
            p.commands->ResourceBarrier(1,&mb);
        }
        output=barrier(out,D3D12_RESOURCE_STATE_RENDER_TARGET,output_state);result=barrier(p.buffers[2].Get(),kAllReadState,D3D12_RESOURCE_STATE_COMMON);
        alpha=barrier(b,kAllReadState,D3D12_RESOURCE_STATE_COMMON);p.commands->ResourceBarrier(1,&alpha);
        if(b!=a){auto peer=barrier(a,kAllReadState,D3D12_RESOURCE_STATE_COMMON);p.commands->ResourceBarrier(1,&peer);}
        if(output_state!=D3D12_RESOURCE_STATE_RENDER_TARGET)p.commands->ResourceBarrier(1,&output);
        p.commands->ResourceBarrier(1,&result);if(timing.last){mark(4);mark(6);}
        if(timing.last&&timing.queries&&timing.readback)p.commands->ResolveQueryData(timing.queries,D3D12_QUERY_TYPE_TIMESTAMP,timing.base,7,timing.readback,timing.base*sizeof(std::uint64_t));
        const bool wait=completion==Completion::wait;
        p.execute(diagnostic,fraction_eyes,true,wait);
        if(wait){p.inflight_images.clear();p.inflight_owners.clear();}
        return S_OK;
    }catch(HRESULT hr){if(impl_&&hr!=E_PENDING)impl_->failure=hr;return hr;}
    catch(...){if(impl_)impl_->failure=E_FAIL;return E_FAIL;}
}
HRESULT D3D12Rife::generate_batch(ID3D12Resource* a,ID3D12Resource* b,
    std::span<const D3D12ReprojectionView> av,std::span<const D3D12ReprojectionView> bv,
    std::span<const Output> outputs,D3D12_RESOURCE_STATES state,Completion completion,
    std::span<const MotionGuide> guides,std::shared_ptr<const void> guide_owner) noexcept {
    if(!impl_||outputs.empty()||outputs.size()>5)return E_INVALIDARG;
    if(outputs.size()==1){const auto& o=outputs[0];return generate(a,b,o.image,av,bv,o.views,o.a_rotations,o.b_rotations,state,o.fraction,o.timing,completion,guides,std::move(guide_owner));}
    auto& p=*impl_;
    auto poison_single=[&](HRESULT hr){if(hr!=E_PENDING)p.failure=hr;return hr;};
    try{
        if(FAILED(p.failure))return p.failure;
        for(const auto& o:outputs)if(!a||!b||!o.image||av.empty()||av.size()>2||bv.size()!=av.size()||o.views.size()!=av.size()||o.a_rotations.size()!=av.size()||o.b_rotations.size()!=av.size()||!(o.fraction>=.05F&&o.fraction<=.95F))return E_INVALIDARG;
            const auto desc=b->GetDesc();
            const auto roi=rect_of(bv[0],desc);
            const UINT raw_w=std::max(32U,static_cast<UINT>(std::ceil(roi.width*p.scale)));
            const UINT raw_h=std::max(32U,static_cast<UINT>(std::ceil(roi.height*p.scale)));
            const bool is_vulkan=p.worker && p.worker->vulkan();
            const UINT w=is_vulkan?(raw_w+31)/32*32:raw_w,h=is_vulkan?(raw_h+31)/32*32:raw_h;
            p.size(w,h,static_cast<UINT>(av.size()));
            const int batch_anti_shimmer=rife_anti_shimmer_mode();
            p.active_anti_shimmer=batch_anti_shimmer;
#if defined(_M_X64) || defined(__x86_64__)
            const bool is_inproc=p.inproc!=nullptr;
#else
            constexpr bool is_inproc=false;
#endif
            // Ensure prior deferred compose retired before reusing allocators,
            // descriptors, or shared buffers.
            p.wait_submitted();
            p.inflight_images.clear();
            p.inflight_owners.clear();
            if(batch_anti_shimmer<2)p.release_mv_splat();
            if(!hybrid_hud_fix_enabled())p.release_still_mask();
            p.inflight_images.reserve(2+outputs.size()+3);
            p.inflight_images.emplace_back(a);
            p.inflight_images.emplace_back(b);
            for(const auto& o:outputs)p.inflight_images.emplace_back(o.image);

            const size_t ref_idx=outputs.size()/2;
            const auto& ref=outputs[ref_idx];
            auto& flight=bridge_flight_logger();
            auto* diagnostic=flight.enabled()?&flight:nullptr;
            const auto dimensions=(static_cast<std::uint64_t>(w)<<32)|h;
            const auto batch_identity=(static_cast<std::uint64_t>(p.eyes)<<32)|outputs.size();
            const auto mark=[&](const Timing& t,UINT query){if(t.queries)p.commands->EndQuery(t.queries,D3D12_QUERY_TYPE_TIMESTAMP,t.base+query);};
            const auto& t0=outputs.front().timing;
            const auto& tlast=outputs.back().timing;

            // 1. Pack A and B ONCE in the midpoint reference camera.
            p.begin(false);
            if(t0.first){mark(t0,0);mark(t0,5);}
            if(t0.input_queries)p.commands->EndQuery(t0.input_queries,D3D12_QUERY_TYPE_TIMESTAMP,4);
            for(const auto& o:outputs){
                std::uint64_t covered=0;
                for(const auto& view:o.views){const auto rect=rect_of(view,desc);covered+=static_cast<std::uint64_t>(rect.width)*rect.height;}
                if(covered!=desc.Width*desc.Height*desc.DepthOrArraySize){
                    auto bs=barrier(b,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE);
                    auto os=barrier(o.image,state,D3D12_RESOURCE_STATE_COPY_DEST);
                    p.commands->ResourceBarrier(1,&bs);p.commands->ResourceBarrier(1,&os);p.commands->CopyResource(o.image,b);
                    bs=barrier(b,D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON);
                    os=barrier(o.image,D3D12_RESOURCE_STATE_COPY_DEST,state);
                    p.commands->ResourceBarrier(1,&bs);p.commands->ResourceBarrier(1,&os);
                }
            }
            p.commands->SetPipelineState(p.pack.Get());
            p.commands->SetComputeRootSignature(p.root.Get());
            ID3D12DescriptorHeap* pack_heaps[]{p.heap.Get()};
            p.commands->SetDescriptorHeaps(1,pack_heaps);
            auto before_a=barrier(a,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            p.commands->ResourceBarrier(1,&before_a);
            if(b!=a){
                auto before_b=barrier(b,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                p.commands->ResourceBarrier(1,&before_b);
            }
            for(unsigned source_index=0;source_index<2;++source_index){
                const UINT base=source_index*kRifeDescriptorStride;
                auto* resource=source_index?b:a;auto* peer=source_index?a:b;
                const auto d=resource->GetDesc();const auto peer_d=peer->GetDesc();
                auto views=source_index?bv:av;auto peer_views=source_index?av:bv;
                auto rotations=source_index?ref.b_rotations:ref.a_rotations;
                auto peer_rotations=source_index?ref.a_rotations:ref.b_rotations;
                D3D12_SHADER_RESOURCE_VIEW_DESC srv{};srv.Format=p.format;srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;srv.Texture2DArray.MipLevels=1;srv.Texture2DArray.ArraySize=d.DepthOrArraySize;
                p.device->CreateShaderResourceView(resource,&srv,p.cpu(base));
                D3D12_SHADER_RESOURCE_VIEW_DESC peer_srv=srv;peer_srv.Texture2DArray.ArraySize=peer_d.DepthOrArraySize;
                p.device->CreateShaderResourceView(peer,&peer_srv,p.cpu(base+1));
                auto input=barrier(p.buffers[source_index].Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                p.commands->ResourceBarrier(1,&input);
                D3D12_UNORDERED_ACCESS_VIEW_DESC selected{};selected.Format=DXGI_FORMAT_R16_FLOAT;
                selected.ViewDimension=D3D12_UAV_DIMENSION_BUFFER;selected.Buffer.NumElements=w*h*p.eyes*3;
                p.device->CreateUnorderedAccessView(p.buffers[source_index].Get(),nullptr,&selected,p.cpu(base+6U));
                p.commands->SetComputeRootDescriptorTable(1,p.gpu(base));
                for(UINT eye=0;eye<p.eyes;++eye){
                    auto constants=p.params(views[eye],ref.views[eye],d,rotations[eye],eye,p.active_anti_shimmer,0.5F);
                    constants.rotation_a=peer_rotations[eye];
                    constants.fov_a=tangents(peer_views[eye].fov);
                    constants.reserved=peer_views[eye].array_slice==UINT_MAX?eye:peer_views[eye].array_slice;
                    p.commands->SetComputeRoot32BitConstants(0,kRifeRootConstantCount,&constants,0);
                    p.commands->Dispatch((w+7)/8,(h+7)/8,1);
                }
                input=barrier(p.buffers[source_index].Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_COMMON);
                p.commands->ResourceBarrier(1,&input);
            }
            auto after_a=barrier(a,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
            p.commands->ResourceBarrier(1,&after_a);
            if(b!=a){
                auto after_b=barrier(b,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
                p.commands->ResourceBarrier(1,&after_b);
            }
            if(t0.first)mark(t0,1);
            if(t0.input_queries)p.commands->EndQuery(t0.input_queries,D3D12_QUERY_TYPE_TIMESTAMP,5);
            p.execute(diagnostic,batch_identity,false,!is_inproc);

            // 2. Run RIFE neural inference ONCE at t = 0.5.
            std::int32_t backend_flags{};
#if defined(_M_X64) || defined(__x86_64__)
            if(p.inproc){
                const auto pack_signal=++p.interop_value;
                check(p.queue->Signal(p.interop_fence.Get(),pack_signal));
                const auto cuda_signal=++p.interop_value;
                rife_phase(diagnostic,BridgeFlightOperation::rife_infer,p.id,dimensions,batch_identity,[&]{
                    check(p.inproc->infer(p.id,p.model,0.5F,pack_signal,cuda_signal,diagnostic?&backend_flags:nullptr));
                });
                if(diagnostic)flight.event(BridgeFlightOperation::rife_backend,backend_flags,p.id,dimensions,batch_identity);
                check(p.queue->Wait(p.interop_fence.Get(),cuda_signal));
            }else
#endif
            {
                rife_phase(diagnostic,BridgeFlightOperation::rife_infer,p.id,dimensions,batch_identity,[&]{
                    check(p.worker->request("{\"op\":\"infer\",\"id\":"+std::to_string(p.id)+",\"model\":"+std::to_string(p.model)+",\"fraction\":0.5}",diagnostic?&backend_flags:nullptr));
                });
                if(diagnostic)flight.event(BridgeFlightOperation::rife_backend,backend_flags,p.id,dimensions,batch_identity);
            }

            // 3. Compose ALL synthetic outputs in a single command list,
            //    re-timing the midpoint flow and occlusion mask to each fraction.
            bool use_guides=p.active_anti_shimmer>=2 && guides.size()>=p.eyes;
            bool use_hud=hybrid_hud_fix_enabled();
            const int hud_str=hybrid_hud_strength();
            const int hud_mrg=hybrid_hud_margin();
            UINT splat_w=0,splat_h=0;
            if(use_guides){
                splat_w=std::clamp((roi.width+2U)/3U,64U,1664U);
                splat_h=std::clamp((roi.height+2U)/3U,64U,1664U);
                try{
                    p.ensure_mv_splat(splat_w,splat_h,p.eyes);
                }catch(...){
                    use_guides=false;splat_w=splat_h=0;
                }
            }
            if(use_hud){
                const UINT sm_w=static_cast<UINT>((desc.Width+1U)/2U);
                const UINT sm_h=(desc.Height+1U)/2U;
                try{
                    p.ensure_still_mask(sm_w,sm_h,p.eyes);
                }catch(...){
                    use_hud=false;
                }
            }
            const bool bind_guides=(use_guides || use_hud) && guides.size()>=p.eyes;
            if(bind_guides){
                if(guide_owner)p.inflight_owners.push_back(std::move(guide_owner));
                for(UINT eye=0;eye<p.eyes;++eye)if(guides[eye].resource)p.inflight_images.emplace_back(guides[eye].resource);
            }
            if(use_guides && p.mv_splat)p.inflight_images.emplace_back(p.mv_splat);
            if(use_hud && p.still_mask)p.inflight_images.emplace_back(p.still_mask);
            const auto null_mv=null_motion_srv();
            for(UINT eye=0;eye<p.eyes;++eye){
                const UINT base=(2U+eye)*kRifeDescriptorStride;
                for(UINT source_index=0;source_index<2;++source_index){
                    auto* resource=source_index?b:a;const auto description=resource->GetDesc();
                    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};srv.Format=p.format;srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                    srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;srv.Texture2DArray.MipLevels=1;srv.Texture2DArray.ArraySize=description.DepthOrArraySize;
                    p.device->CreateShaderResourceView(resource,&srv,p.cpu(base+source_index));
                }
                if(bind_guides && guides[eye].resource && guides[eye].format!=DXGI_FORMAT_UNKNOWN){
                    D3D12_SHADER_RESOURCE_VIEW_DESC mv_srv{};
                    mv_srv.Format=guides[eye].format;
                    mv_srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                    mv_srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    mv_srv.Texture2DArray.MostDetailedMip=0;
                    mv_srv.Texture2DArray.MipLevels=1;
                    mv_srv.Texture2DArray.FirstArraySlice=guides[eye].array_slice;
                    mv_srv.Texture2DArray.ArraySize=1;
                    p.device->CreateShaderResourceView(guides[eye].resource,&mv_srv,p.cpu(base+3));
                }else{
                    p.device->CreateShaderResourceView(nullptr,&null_mv,p.cpu(base+3));
                }
            }

            p.begin(true);
            if(tlast.last){mark(tlast,2);mark(tlast,3);}
            constexpr D3D12_RESOURCE_STATES kAllReadState=
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE|D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
            auto result_in=barrier(p.buffers[2].Get(),D3D12_RESOURCE_STATE_COMMON,kAllReadState);
            auto b_in=barrier(b,D3D12_RESOURCE_STATE_COMMON,kAllReadState);
            p.commands->ResourceBarrier(1,&b_in);
            if(b!=a){
                auto a_in=barrier(a,D3D12_RESOURCE_STATE_COMMON,kAllReadState);
                p.commands->ResourceBarrier(1,&a_in);
            }
            p.commands->ResourceBarrier(1,&result_in);
            std::array<std::pair<ID3D12Resource*,D3D12_RESOURCE_STATES>,2> mv_barriers{};
            UINT mv_barrier_count=0;
            ID3D12DescriptorHeap* heaps[]{p.heap.Get()};
            p.commands->SetDescriptorHeaps(1,heaps);
            if(bind_guides){
                for(UINT eye=0;eye<p.eyes;++eye){
                    auto* res=guides[eye].resource;
                    const auto st=guides[eye].resource_state;
                    if(!res || st==kAllReadState)continue;
                    bool dup=false;
                    for(UINT j=0;j<mv_barrier_count;++j)if(mv_barriers[j].first==res){dup=true;break;}
                    if(!dup)mv_barriers[mv_barrier_count++]={res,st};
                }
                for(UINT j=0;j<mv_barrier_count;++j){
                    auto mb=barrier(mv_barriers[j].first,mv_barriers[j].second,kAllReadState);
                    p.commands->ResourceBarrier(1,&mb);
                }
            }
            if(use_hud){
                p.dispatch_still_mask(desc,av,bv,ref.views,ref.a_rotations,ref.b_rotations,guides,bind_guides,hud_str,hud_mrg);
            }
            const UINT rtv_stride=p.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            const UINT sdims=use_hud?((p.still_height<<16U)|(p.still_width&0xFFFFU)):0U;
            for(size_t out_i=0;out_i<outputs.size();++out_i){
                const auto& o=outputs[out_i];
                if(use_guides){
                    auto sb=barrier(p.mv_splat.Get(),
                        out_i==0?D3D12_RESOURCE_STATE_COMMON:D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                        D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    p.commands->ResourceBarrier(1,&sb);
                    p.commands->SetComputeRootSignature(p.root.Get());
                    p.commands->SetPipelineState(p.clear_splat.Get());
                    for(UINT eye=0;eye<p.eyes;++eye){
                        p.commands->SetComputeRootDescriptorTable(1,p.gpu((2U+eye)*kRifeDescriptorStride));
                        auto constants=p.params(bv[eye],o.views[eye],desc,o.b_rotations[eye],eye,p.active_anti_shimmer,o.fraction,&guides[eye],splat_w,splat_h,eye,0U);
                        p.commands->SetComputeRoot32BitConstants(0,kRifeRootConstantCount,&constants,0);
                        p.commands->Dispatch((splat_w+7U)/8U,(splat_h+7U)/8U,1U);
                    }
                    D3D12_RESOURCE_BARRIER uav_b{};uav_b.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;uav_b.UAV.pResource=p.mv_splat.Get();
                    p.commands->ResourceBarrier(1,&uav_b);
                    p.commands->SetPipelineState(p.splat_mv.Get());
                    for(UINT eye=0;eye<p.eyes;++eye){
                        if(!guides[eye].resource)continue;
                        const auto src_r=rect_of(bv[eye],desc);
                        const auto& out_r=guides[eye].output_rect;
                        const auto& smp_r=guides[eye].sample_rect;
                        const float ow=std::max(out_r[2],1.0F),oh=std::max(out_r[3],1.0F);
                        const float u0=std::clamp((float(src_r.offset_x)-out_r[0])/ow,0.0F,1.0F);
                        const float u1=std::clamp((float(src_r.offset_x+src_r.width)-out_r[0])/ow,0.0F,1.0F);
                        const float v0=std::clamp((float(src_r.offset_y)-out_r[1])/oh,0.0F,1.0F);
                        const float v1=std::clamp((float(src_r.offset_y+src_r.height)-out_r[1])/oh,0.0F,1.0F);
                        const int min_x=std::max(int(std::floor(smp_r[0])),int(std::floor(smp_r[0]+u0*smp_r[2])));
                        const int min_y=std::max(int(std::floor(smp_r[1])),int(std::floor(smp_r[1]+v0*smp_r[3])));
                        const int max_x=std::min(int(std::ceil(smp_r[0]+smp_r[2])),int(std::ceil(smp_r[0]+u1*smp_r[2])));
                        const int max_y=std::min(int(std::ceil(smp_r[1]+smp_r[3])),int(std::ceil(smp_r[1]+v1*smp_r[3])));
                        if(max_x<=min_x || max_y<=min_y)continue;
                        const UINT box_w=static_cast<UINT>(max_x-min_x);
                        const UINT box_h=static_cast<UINT>(max_y-min_y);
                        const UINT origin=(static_cast<UINT>(std::max(min_y,0))<<16U)|(static_cast<UINT>(std::max(min_x,0))&0xFFFFU);
                        p.commands->SetComputeRootDescriptorTable(1,p.gpu((2U+eye)*kRifeDescriptorStride));
                        auto constants=p.params(bv[eye],o.views[eye],desc,o.b_rotations[eye],eye,p.active_anti_shimmer,o.fraction,&guides[eye],splat_w,splat_h,eye,origin);
                        constants.rotation_a=o.a_rotations[eye];constants.fov_a=tangents(av[eye].fov);
                        constants.reserved=av[eye].array_slice==UINT_MAX?eye:av[eye].array_slice;
                        p.commands->SetComputeRoot32BitConstants(0,kRifeRootConstantCount,&constants,0);
                        p.commands->Dispatch(((box_w+1U)/2U+7U)/8U,((box_h+1U)/2U+7U)/8U,1U);
                    }
                    sb=barrier(p.mv_splat.Get(),D3D12_RESOURCE_STATE_UNORDERED_ACCESS,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                    p.commands->ResourceBarrier(1,&sb);
                }
                if(state!=D3D12_RESOURCE_STATE_RENDER_TARGET){
                    auto out_in=barrier(o.image,state,D3D12_RESOURCE_STATE_RENDER_TARGET);
                    p.commands->ResourceBarrier(1,&out_in);
                }
                p.commands->SetPipelineState(p.unpack.Get());
                p.commands->SetGraphicsRootSignature(p.root.Get());
                p.commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                const bool need_retime=!(out_i==ref_idx && std::fabs(o.fraction-0.5F)<1e-4F);
                for(UINT eye=0;eye<p.eyes;++eye){
                    const auto r=rect_of(o.views[eye],desc);
                    const auto slice=o.views[eye].array_slice==UINT_MAX?eye:o.views[eye].array_slice;
                    D3D12_RENDER_TARGET_VIEW_DESC rtv{};rtv.Format=p.format;rtv.ViewDimension=D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
                    rtv.Texture2DArray.FirstArraySlice=slice;rtv.Texture2DArray.ArraySize=1;
                    auto handle=p.rtvs->GetCPUDescriptorHandleForHeapStart();
                    handle.ptr+=(out_i*2U+eye)*rtv_stride;
                    p.device->CreateRenderTargetView(o.image,&rtv,handle);
                    p.commands->OMSetRenderTargets(1,&handle,FALSE,nullptr);
                    D3D12_VIEWPORT viewport{float(r.offset_x),float(r.offset_y),float(r.width),float(r.height),0,1};
                    D3D12_RECT scissor{LONG(r.offset_x),LONG(r.offset_y),LONG(r.offset_x+r.width),LONG(r.offset_y+r.height)};
                    p.commands->RSSetViewports(1,&viewport);p.commands->RSSetScissorRects(1,&scissor);
                    p.commands->SetGraphicsRootDescriptorTable(1,p.gpu((2U+eye)*kRifeDescriptorStride));
                    const MotionGuide* eye_guide=(use_guides && guides[eye].resource)?&guides[eye]:nullptr;
                    const std::array<float,4> ref_rot=(out_i==ref_idx)
                        ? std::array<float,4>{0.0F,0.0F,0.0F,1.0F}
                        : quat_mul(quat_conj(ref.b_rotations[eye]),o.b_rotations[eye]);
                    auto constants=p.params(bv[eye],o.views[eye],desc,o.b_rotations[eye],eye,p.active_anti_shimmer,o.fraction,eye_guide,splat_w,splat_h,eye,0U,need_retime,ref_rot,
                        Impl::pack_hud_flags(use_hud,hud_str,hud_mrg,0U,false,eye),sdims);
                    constants.offset=eye*w*h*5;constants.rotation_a=o.a_rotations[eye];constants.fov_a=tangents(av[eye].fov);
                    constants.reserved=av[eye].array_slice==UINT_MAX?eye:av[eye].array_slice;
                    p.commands->SetGraphicsRoot32BitConstants(0,kRifeRootConstantCount,&constants,0);
                    p.commands->DrawInstanced(3,1,0,0);
                }
                if(state!=D3D12_RESOURCE_STATE_RENDER_TARGET){
                    auto out_out=barrier(o.image,D3D12_RESOURCE_STATE_RENDER_TARGET,state);
                    p.commands->ResourceBarrier(1,&out_out);
                }
            }
            if(use_guides){
                auto sb=barrier(p.mv_splat.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
                p.commands->ResourceBarrier(1,&sb);
            }
            if(use_hud){
                auto smb=barrier(p.still_mask.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COMMON);
                p.commands->ResourceBarrier(1,&smb);
            }
            for(UINT j=0;j<mv_barrier_count;++j){
                auto mb=barrier(mv_barriers[j].first,kAllReadState,mv_barriers[j].second);
                p.commands->ResourceBarrier(1,&mb);
            }
            auto result_out=barrier(p.buffers[2].Get(),kAllReadState,D3D12_RESOURCE_STATE_COMMON);
            auto b_out=barrier(b,kAllReadState,D3D12_RESOURCE_STATE_COMMON);
            p.commands->ResourceBarrier(1,&b_out);
            if(b!=a){
                auto a_out=barrier(a,kAllReadState,D3D12_RESOURCE_STATE_COMMON);
                p.commands->ResourceBarrier(1,&a_out);
            }
            p.commands->ResourceBarrier(1,&result_out);
            if(tlast.last){mark(tlast,4);mark(tlast,6);}
            if(tlast.last&&tlast.queries&&tlast.readback)p.commands->ResolveQueryData(tlast.queries,D3D12_QUERY_TYPE_TIMESTAMP,tlast.base,7,tlast.readback,tlast.base*sizeof(std::uint64_t));
            const bool wait=completion==Completion::wait;
            p.execute(diagnostic,batch_identity,true,wait);
            if(wait){p.inflight_images.clear();p.inflight_owners.clear();}
            return S_OK;
    }catch(HRESULT hr){return poison_single(hr);}catch(...){return poison_single(E_FAIL);}
}
}
