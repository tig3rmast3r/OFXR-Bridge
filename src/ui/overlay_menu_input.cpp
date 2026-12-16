#include "xrfg/overlay_menu_input.hpp"
#include "xrfg/window_thread_dispatch.hpp"
#include "xrfg/overlay_menu_input_state.hpp"
#include "xrfg/autonomous_control.hpp"
#include "vendor/imgui/imgui.h"
#include <windows.h>
#include <windowsx.h>
#define DIRECTINPUT_VERSION 0x0800
#include <dinput.h>
#include <safetyhook.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <cfloat>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace xrfg {
namespace {
using overlay_input_detail::ButtonMask;
using overlay_input_detail::VirtualCursor;
constexpr UINT control_message=WM_APP+0x4B3;
constexpr WPARAM control_cookie=0x4F465852;
constexpr WPARAM confine_cookie=0x4F465853;
constexpr std::uint64_t kDiagSetCursorPatchedC3=1ULL<<13;
constexpr std::uint64_t kDiagForegroundOwned=1ULL<<14;
constexpr std::uint64_t kDiagWndProcAttached=1ULL<<15;
constexpr std::uint64_t kDiagWndProcReattached=1ULL<<16;
constexpr std::uint64_t kDiagTogglePoll=1ULL<<17;
constexpr std::uint64_t kDiagToggleWndProc=1ULL<<18;
constexpr std::uint64_t kDiagOpenAttempted=1ULL<<19;
constexpr std::uint64_t kDiagCaptureServiced=1ULL<<20;
constexpr std::uint64_t kDiagRawRegFailed=1ULL<<21;
constexpr std::uint64_t kDiagSetCaptureFailed=1ULL<<22;
constexpr std::uint64_t kDiagPhaseTimeout=1ULL<<23;
constexpr std::uint64_t kDiagClosedCaptureChanged=1ULL<<24;
constexpr std::uint64_t kDiagClosedFocusLoss=1ULL<<25;
struct ForwardedMessage {HWND window{};UINT message{};WPARAM wp{};LPARAM lp{};};
struct ForwardScope {
    bool active{};
    ForwardScope(HWND window,UINT message,WPARAM wp,LPARAM lp);
    ~ForwardScope();
};
thread_local std::array<ForwardedMessage,16> forwarded_messages{};
thread_local unsigned forwarded_depth{};
bool is_forwarded_cycle(HWND window,UINT message,WPARAM wp,LPARAM lp) noexcept {
    if(forwarded_depth>=forwarded_messages.size())return true;
    for(unsigned i=0;i<forwarded_depth;++i) {
        const auto& m=forwarded_messages[i];
        if(m.window==window&&m.message==message&&m.wp==wp&&m.lp==lp)return true;
    }
    return false;
}
ForwardScope::ForwardScope(HWND window,UINT message,WPARAM wp,LPARAM lp) {
    if(forwarded_depth<forwarded_messages.size()) {
        forwarded_messages[forwarded_depth++]={window,message,wp,lp};
        active=true;
    }
}
ForwardScope::~ForwardScope() {if(active&&forwarded_depth)--forwarded_depth;}
struct WindowProcedureEntry {WNDPROC current{};WNDPROC base{};};
thread_local unsigned bypass_depth{};
thread_local unsigned window_dispatch_depth{},capture_transition_depth{};
thread_local HRAWINPUT current_raw_message{};
struct Bypass {Bypass(){++bypass_depth;}~Bypass(){--bypass_depth;}};
struct WindowDispatch {
    unsigned saved_bypass{bypass_depth};
    WindowDispatch(){bypass_depth=0;++window_dispatch_depth;}
    ~WindowDispatch(){--window_dispatch_depth;bypass_depth=saved_bypass;}
};
struct Transition {Transition(){++capture_transition_depth;}~Transition(){--capture_transition_depth;}};
struct RawDecision {HRAWINPUT handle{};bool suppress{};USHORT allowed_mouse_ups{};};
enum class CapturePhase {idle,acquiring,active,restoring};
struct Capture {
    HWND window{};
    bool ready{},raw_registered{},owns_capture{},saved_clip_active{},deferred_clip{},deferred_clip_null{};
    RECT saved_clip{},requested_clip{};
    HWND saved_capture{},requested_capture{};
    bool deferred_capture{};
    std::array<RAWINPUTDEVICE,2> saved_raw{},requested_raw{};
    std::array<bool,2> had_raw{},deferred_raw{};
};
struct DirectHook {
    SafetyHookInline get_state,get_data,release;
    void* state_entry{};void* data_entry{};void* release_entry{};
};
struct State {
    std::mutex mutex,install_mutex;
    std::unordered_set<std::uint64_t> owners;
    std::unordered_map<HWND,WindowProcedureEntry> procedures;
    std::uint64_t active_owner{},next_owner{1};
    HWND target{};
    bool open{},focused{},toggle_latched{},esc_latched{},raw_mouse_seen{};
    POINT stable_cursor{},stable_physical_cursor{};
    VirtualCursor cursor;
    ButtonMask keyboard,mouse;
    std::vector<OverlayMenuInputEvent> events;
    std::array<RawDecision,128> decisions{};
    std::size_t decision_cursor{};
    Capture capture;
    CapturePhase phase{CapturePhase::idle};
    std::uint64_t revision{},phase_tick{},reattach_window_tick{},last_reattach_tick{};
    unsigned phase_retries{},reattach_burst{};
    bool confine_cursor{},session_focused{true},confine_applied{};
    HWND confine_window{};
    RECT confine_client_rect{};
    bool pre_confine_clip_saved{},pre_confine_clip_active{};
    RECT pre_confine_clip{};
    bool game_clip_known{},game_clip_null{};
    RECT game_clip{};
    std::uint64_t last_confine_check_tick{};
    wchar_t high_surrogate{};
    SafetyHookInline raw_data,raw_buffer,register_raw,set_pos,get_pos,set_physical,get_physical,
        clip,set_capture,release_capture,async_key,key_state,keyboard_state;
    bool hooks_ready{},set_pos_deferred{};
    std::uint64_t hook_mask{},diag_flags{};
    std::uint16_t reattach_count{},last_win32_error{};
    std::array<DirectHook,8> direct;
    std::unordered_map<void*,unsigned> direct_kind;
    std::unordered_map<void*,overlay_input_detail::BufferedButtons> direct_buttons;
    HMODULE direct_module{};
};
State& state(){static auto* value=new State;return *value;}
HWND foreground_owned() {
    HWND foreground=GetForegroundWindow();DWORD pid{};
    if(!foreground||!GetWindowThreadProcessId(foreground,&pid)||pid!=GetCurrentProcessId())return nullptr;
    return GetAncestor(foreground,GA_ROOT);
}
bool blocking_locked(const State& s){return !bypass_depth&&s.open&&s.focused&&s.target==foreground_owned();}
void event_locked(State& s,OverlayMenuInputEvent e){
    // Bounded even when an XR session stops producing frames. Snapshot state
    // reconciles the final key/button state if the event queue reaches capacity.
    if(s.events.size()<2048)s.events.push_back(e);
}
void position_locked(State& s){event_locked(s,{OverlayMenuInputEventKind::mouse_position,s.cursor.x,s.cursor.y});}
SHORT physical_key(int key) {
    using Read=SHORT(WINAPI*)(int);
    static Read read=[] {
        HMODULE module=GetModuleHandleW(L"win32u.dll");
        return module?reinterpret_cast<Read>(GetProcAddress(module,"NtUserGetAsyncKeyState")):nullptr;
    }();
    if(read)return read(key);
    Bypass guard;return GetAsyncKeyState(key);
}
int raw_slot(const RAWINPUTDEVICE& r){return r.usUsagePage==1&&r.usUsage==2?0:r.usUsagePage==1&&r.usUsage==6?1:-1;}
bool same_rect(const RECT& a,const RECT& b){return a.left==b.left&&a.top==b.top&&a.right==b.right&&a.bottom==b.bottom;}
bool rect_contained_in(const RECT& inner,const RECT& outer) noexcept {
    return inner.right>inner.left&&inner.bottom>inner.top&&
        inner.left>=outer.left&&inner.top>=outer.top&&inner.right<=outer.right&&inner.bottom<=outer.bottom;
}
bool window_client_screen_rect(HWND window,RECT& out) noexcept {
    RECT client{};
    if(!window||!IsWindow(window)||IsIconic(window)||!GetClientRect(window,&client))return false;
    if(client.right<=client.left||client.bottom<=client.top)return false;
    POINT tl{client.left,client.top},br{client.right,client.bottom};
    if(!ClientToScreen(window,&tl)||!ClientToScreen(window,&br))return false;
    if(tl.x>br.x)std::swap(tl.x,br.x);
    if(tl.y>br.y)std::swap(tl.y,br.y);
    if(br.x<=tl.x||br.y<=tl.y)return false;
    out={tl.x,tl.y,br.x,br.y};
    return true;
}
RECT clamp_clip_to_window(const RECT* requested,const RECT& client) noexcept {
    if(!requested)return client;
    RECT clamped{};
    if(IntersectRect(&clamped,requested,&client)&&clamped.right>clamped.left&&clamped.bottom>clamped.top)return clamped;
    return client;
}
void service_capture(HWND window,std::uint64_t revision);
void service_confinement(HWND window);
void dispatch_confinement(HWND window);
void release_game_confinement_now() noexcept;
void detach_windows_if_idle();
LRESULT CALLBACK window_proc(HWND window,UINT message,WPARAM wp,LPARAM lp);

bool attach(HWND window,bool force_reattach=false) {
    if(!window||window!=foreground_owned())return false;
    auto& s=state();std::scoped_lock installation(s.install_mutex);
    auto current=reinterpret_cast<WNDPROC>(GetWindowLongPtrW(window,GWLP_WNDPROC));
    if(!current)return false;
    if(current==window_proc) {
        std::scoped_lock lock(s.mutex);
        if(s.procedures.contains(window)){s.target=window;return true;}
        return false;
    }
    bool existed{};
    WindowProcedureEntry saved{};
    {std::scoped_lock lock(s.mutex);
        if(auto found=s.procedures.find(window);found!=s.procedures.end()){
            existed=true;saved=found->second;
            const auto now=GetTickCount64();
            if(!force_reattach&&s.reattach_burst>=4&&now-s.last_reattach_tick<500) {
                s.target=window;return true;
            }
            found->second.current=current;
        }
        else s.procedures.emplace(window,WindowProcedureEntry{current,current});
    }
    SetLastError(0);
    auto actual_previous=reinterpret_cast<WNDPROC>(SetWindowLongPtrW(window,GWLP_WNDPROC,reinterpret_cast<LONG_PTR>(window_proc)));
    const DWORD err=GetLastError();
    if(!actual_previous&&err) {
        std::scoped_lock lock(s.mutex);
        s.last_win32_error=static_cast<std::uint16_t>(err);
        if(existed)s.procedures[window]=saved;else s.procedures.erase(window);
        return false;
    }
    {std::scoped_lock lock(s.mutex);
        auto& entry=s.procedures[window];
        entry.current=actual_previous;
        if(!existed)entry.base=actual_previous;
        else {
            const auto now=GetTickCount64();
            if(now-s.reattach_window_tick>=1000){s.reattach_window_tick=now;s.reattach_burst=0;}
            ++s.reattach_burst;s.last_reattach_tick=now;
            s.diag_flags|=kDiagWndProcReattached;++s.reattach_count;
        }
        s.target=window;
    }
    return true;
}
void request_close() noexcept {
    auto& s=state();HWND window{};std::uint64_t revision{};
    {std::scoped_lock lock(s.mutex);
        if(!s.open)return;
        s.open=false;s.focused=false;s.active_owner=0;window=s.capture.window?s.capture.window:s.target;
        revision=++s.revision;s.phase_tick=GetTickCount64();s.phase_retries=0;
        s.cursor.reset_seeds();s.raw_mouse_seen=false;s.high_surrogate=0;
        event_locked(s,{OverlayMenuInputEventKind::focus,0,0,0,false});
    }
    // Capture APIs run on the HWND thread, without the state mutex. Posting
    // avoids SendMessage cross-thread lock inversions with the game's WndProc.
    if(window&&IsWindow(window)) {
        if(GetWindowThreadProcessId(window,nullptr)==GetCurrentThreadId()&&!window_dispatch_depth&&!capture_transition_depth)service_capture(window,revision);
        else PostMessageW(window,control_message,control_cookie,LPARAM(revision));
    }
}
bool request_open(std::uint64_t owner) {
    auto& s=state();
    {std::scoped_lock lock(s.mutex);s.diag_flags|=kDiagOpenAttempted;}
    HWND window=foreground_owned();if(!window||!attach(window,true))return false;
    POINT cursor{},physical{};{Bypass bypass;GetCursorPos(&cursor);GetPhysicalCursorPos(&physical);}
    std::array<bool,256> held{};for(unsigned k=0;k<256;++k)held[k]=(physical_key(int(k))&0x8000)!=0;
    {std::scoped_lock lock(s.mutex);
        if(!s.owners.contains(owner)||!s.hooks_ready)return false;
        if(s.open)return s.active_owner==owner;
        // Capture restoration must finish before another ownership transition.
        if(s.phase!=CapturePhase::idle)return false;
        s.phase=CapturePhase::acquiring;s.phase_tick=GetTickCount64();s.phase_retries=0;
        s.capture={};s.capture.window=window;++s.revision;
        s.open=s.focused=true;s.active_owner=owner;s.stable_cursor=cursor;s.stable_physical_cursor=physical;
        // The game may have received these presses before the API layer loaded.
        // Seed their ownership as game-held so their eventual release passes.
        for(unsigned k=0;k<256;++k)if(held[k])s.keyboard.down[k]=true;
        constexpr unsigned buttons[]{VK_LBUTTON,VK_RBUTTON,VK_MBUTTON,VK_XBUTTON1,VK_XBUTTON2};
        for(unsigned b=0;b<5;++b)if(held[buttons[b]])s.mouse.down[b]=true;
        s.cursor.reset_seeds();s.raw_mouse_seen=false;s.events.clear();
        event_locked(s,{OverlayMenuInputEventKind::focus,0,0,0,true});position_locked(s);
    }
    std::uint64_t revision{};{std::scoped_lock lock(s.mutex);revision=s.revision;}
    if(GetWindowThreadProcessId(window,nullptr)==GetCurrentThreadId()&&!window_dispatch_depth&&!capture_transition_depth)service_capture(window,revision);
    else if(!PostMessageW(window,control_message,control_cookie,LPARAM(revision))){
        const DWORD err=GetLastError();{std::scoped_lock lock(s.mutex);s.last_win32_error=static_cast<std::uint16_t>(err);}
        request_close();return false;
    }
    {std::scoped_lock lock(s.mutex);return s.open&&s.active_owner==owner;}
}
void service_capture(HWND window,std::uint64_t revision) {
    if(!window||GetWindowThreadProcessId(window,nullptr)!=GetCurrentThreadId()||capture_transition_depth)return;
    auto& s=state();Capture capture{};bool opening{};
    {std::scoped_lock lock(s.mutex);
        if(revision!=s.revision||s.capture.window!=window||s.phase==CapturePhase::idle||s.phase==CapturePhase::restoring)return;
        opening=s.open&&s.phase==CapturePhase::acquiring;
        if(s.phase==CapturePhase::active&&s.open)return;
        if(!opening&&!s.capture.ready){s.capture={};s.phase=CapturePhase::idle;return;}
        if(!opening){s.phase=CapturePhase::restoring;s.phase_tick=GetTickCount64();}
    }
    Transition transition;
    if(opening) {
        {std::scoped_lock lock(s.mutex);s.diag_flags|=kDiagCaptureServiced;}
        if(window!=foreground_owned()){request_close();return;}
        Bypass bypass;
        capture.window=window;capture.ready=true;
        bool was_game_confined{};
        bool saved_known{},saved_null{},pre_saved{},pre_active{};
        RECT saved_game{},pre_rect{};
        {std::scoped_lock lock(s.mutex);
            was_game_confined=s.confine_applied;
            saved_known=s.game_clip_known;saved_null=s.game_clip_null;saved_game=s.game_clip;
            pre_saved=s.pre_confine_clip_saved;pre_active=s.pre_confine_clip_active;pre_rect=s.pre_confine_clip;
            s.confine_applied=false;s.confine_window=nullptr;
        }
        if(was_game_confined) {
            // Preserve the game's own clip intent rather than OFXR's gameplay confinement rect.
            if(saved_known){capture.saved_clip_active=!saved_null;capture.saved_clip=saved_game;}
            else if(pre_saved){capture.saved_clip_active=pre_active;capture.saved_clip=pre_rect;}
            else capture.saved_clip_active=false;
        } else {
            GetClipCursor(&capture.saved_clip);
            RECT desktop{GetSystemMetrics(SM_XVIRTUALSCREEN),GetSystemMetrics(SM_YVIRTUALSCREEN),0,0};
            desktop.right=desktop.left+GetSystemMetrics(SM_CXVIRTUALSCREEN);
            desktop.bottom=desktop.top+GetSystemMetrics(SM_CYVIRTUALSCREEN);
            capture.saved_clip_active=!same_rect(capture.saved_clip,desktop);
        }
        GUITHREADINFO gui{sizeof(gui)};GetGUIThreadInfo(GetWindowThreadProcessId(window,nullptr),&gui);
        capture.saved_capture=gui.hwndCapture;
        UINT count{};GetRegisteredRawInputDevices(nullptr,&count,sizeof(RAWINPUTDEVICE));
        if(count&&count<4096) {
            std::vector<RAWINPUTDEVICE> registered(count);
            UINT available=count;
            if(GetRegisteredRawInputDevices(registered.data(),&available,sizeof(RAWINPUTDEVICE))!=UINT(-1))
                for(unsigned i=0;i<available;++i)if(int slot=raw_slot(registered[i]);slot>=0){
                    capture.had_raw[slot]=true;capture.saved_raw[slot]=registered[i];
                }
        }
        {std::scoped_lock lock(s.mutex);
            if(!s.open||s.target!=window||revision!=s.revision){s.capture={};s.phase=CapturePhase::idle;return;}
            s.capture=capture;
        }
        // Preserve the accepted registration behavior, including NOLEGACY for
        // raw-only games. Fall back to basic INPUTSINK if extended flags fail.
        RAWINPUTDEVICE raw[2]{{1,2,RIDEV_INPUTSINK|RIDEV_DEVNOTIFY,window},
                             {1,6,RIDEV_INPUTSINK|RIDEV_DEVNOTIFY,window}};
        for(unsigned i=0;i<2;++i)if(capture.had_raw[i])raw[i].dwFlags|=capture.saved_raw[i].dwFlags&RIDEV_NOLEGACY;
        bool raw_ok=RegisterRawInputDevices(raw,2,sizeof(RAWINPUTDEVICE))!=FALSE;
        if(!raw_ok) {
            RAWINPUTDEVICE fallback[2]{{1,2,RIDEV_INPUTSINK,window},{1,6,RIDEV_INPUTSINK,window}};
            raw_ok=RegisterRawInputDevices(fallback,2,sizeof(RAWINPUTDEVICE))!=FALSE;
        }
        if(!raw_ok) {
            const DWORD err=GetLastError();
            std::scoped_lock lock(s.mutex);
            s.diag_flags|=kDiagRawRegFailed;
            s.last_win32_error=static_cast<std::uint16_t>(err);
        } else {
            std::scoped_lock lock(s.mutex);s.capture.raw_registered=true;
        }
        // Confine the desktop pointer to the game window's client rectangle
        // while the headset menu is open so clicks cannot escape to another
        // desktop window and steal focus. Closing restores the saved/deferred
        // game clip (or transitions into gameplay confinement); focus loss
        // always releases confinement.
        bool wanted{};{std::scoped_lock lock(s.mutex);wanted=s.open&&revision==s.revision;}
        if(wanted) {
            RECT client{};
            if(window_client_screen_rect(window,client)) {
                ClipCursor(&client);
                std::scoped_lock lock(s.mutex);
                s.confine_client_rect=client;
            } else {
                ClipCursor(nullptr);
            }
            SetCapture(window);
            const bool captured=GetCapture()==window;
            std::scoped_lock lock(s.mutex);
            s.capture.owns_capture=captured;
            if(!captured)s.diag_flags|=kDiagSetCaptureFailed;
        }
        bool close_again{};std::uint64_t next{};
        {std::scoped_lock lock(s.mutex);s.phase=CapturePhase::active;s.phase_retries=0;close_again=!s.open||revision!=s.revision;next=s.revision;}
        if(close_again)PostMessageW(window,control_message,control_cookie,LPARAM(next));
    } else {
        {std::scoped_lock lock(s.mutex);capture=s.capture;}
        Bypass bypass;
        if(capture.raw_registered) {
            for(unsigned i=0;i<2;++i) {
                RAWINPUTDEVICE restore{};
                if(capture.deferred_raw[i])restore=capture.requested_raw[i];
                else if(capture.had_raw[i])restore=capture.saved_raw[i];
                else restore={1,USHORT(i?6:2),RIDEV_REMOVE,nullptr};
                // Win32 requires NULL hwnd for RIDEV_REMOVE.
                if(restore.dwFlags&RIDEV_REMOVE)restore.hwndTarget=nullptr;
                RegisterRawInputDevices(&restore,1,sizeof(restore));
            }
        }
        // A focus loss releases confinement instead of trapping the cursor in
        // a background game's saved rectangle.
        bool want_game_confine{};
        {std::scoped_lock lock(s.mutex);
            if(capture.deferred_clip){s.game_clip_known=true;s.game_clip_null=capture.deferred_clip_null;s.game_clip=capture.requested_clip;}
            want_game_confine=s.confine_cursor&&s.session_focused;
        }
        const bool is_foreground=window==foreground_owned();
        if(!is_foreground) {
            ClipCursor(nullptr);
            std::scoped_lock lock(s.mutex);
            s.confine_applied=false;s.confine_window=nullptr;s.confine_client_rect={};
            s.pre_confine_clip_saved=false;s.pre_confine_clip_active=false;
        } else if(want_game_confine) {
            const RECT* desired=capture.deferred_clip?(capture.deferred_clip_null?nullptr:&capture.requested_clip)
                :(capture.saved_clip_active?&capture.saved_clip:nullptr);
            RECT client{};
            if(window_client_screen_rect(window,client)) {
                const RECT target=clamp_clip_to_window(desired,client);
                ClipCursor(&target);
                std::scoped_lock lock(s.mutex);
                s.confine_applied=true;s.confine_window=window;s.confine_client_rect=client;
            } else {
                ClipCursor(desired);
                std::scoped_lock lock(s.mutex);
                s.confine_applied=false;s.confine_window=nullptr;s.confine_client_rect={};
            }
        } else {
            if(capture.deferred_clip)ClipCursor(capture.deferred_clip_null?nullptr:&capture.requested_clip);
            else ClipCursor(capture.saved_clip_active?&capture.saved_clip:nullptr);
            std::scoped_lock lock(s.mutex);
            s.confine_applied=false;s.confine_window=nullptr;s.confine_client_rect={};
            s.pre_confine_clip_saved=false;s.pre_confine_clip_active=false;
        }
        HWND restore=capture.deferred_capture?capture.requested_capture:capture.saved_capture;
        if(restore&&IsWindow(restore)&&is_foreground&&
            GetWindowThreadProcessId(restore,nullptr)==GetCurrentThreadId())SetCapture(restore);
        else if(GetCapture()==window)ReleaseCapture();
        {std::scoped_lock lock(s.mutex);s.capture={};s.phase=CapturePhase::idle;s.phase_retries=0;}
        detach_windows_if_idle();
    }
}
void release_game_confinement_now() noexcept {
    auto& s=state();
    bool release{};
    {std::scoped_lock lock(s.mutex);
        if(s.confine_applied&&!s.open&&s.phase==CapturePhase::idle) {
            release=true;
            s.confine_applied=false;s.confine_window=nullptr;s.confine_client_rect={};
            s.pre_confine_clip_saved=false;s.pre_confine_clip_active=false;
        }
    }
    if(release){Bypass bypass;ClipCursor(nullptr);}
}
void dispatch_confinement(HWND window) {
    if(!window||!IsWindow(window))return;
    if(GetWindowThreadProcessId(window,nullptr)==GetCurrentThreadId()&&!window_dispatch_depth&&!capture_transition_depth)
        service_confinement(window);
    else PostMessageW(window,control_message,confine_cookie,0);
}
void service_confinement(HWND window) {
    if(!window||GetWindowThreadProcessId(window,nullptr)!=GetCurrentThreadId()||capture_transition_depth)return;
    auto& s=state();
    bool open_active{},want_game_confine{},was_applied{};
    bool game_known{},game_null{},pre_saved{},pre_active{};
    RECT game_rect{},pre_rect{},prev_client{};
    {std::scoped_lock lock(s.mutex);
        open_active=s.open&&s.phase==CapturePhase::active&&s.target==window;
        want_game_confine=!s.open&&s.phase==CapturePhase::idle&&s.confine_cursor&&s.session_focused;
        was_applied=s.confine_applied;
        game_known=s.game_clip_known;game_null=s.game_clip_null;game_rect=s.game_clip;
        pre_saved=s.pre_confine_clip_saved;pre_active=s.pre_confine_clip_active;pre_rect=s.pre_confine_clip;
        prev_client=s.confine_client_rect;
    }
    Bypass bypass;
    const bool is_fg=window==foreground_owned();
    if(open_active) {
        if(!is_fg)return;
        RECT client{};
        if(window_client_screen_rect(window,client)) {
            RECT current{};
            if(!GetClipCursor(&current)||!rect_contained_in(current,client)||!same_rect(client,prev_client))
                ClipCursor(&client);
            std::scoped_lock lock(s.mutex);
            if(s.open&&s.target==window)s.confine_client_rect=client;
        }
        return;
    }
    if(want_game_confine&&is_fg) {
        RECT client{};
        if(!window_client_screen_rect(window,client))return;
        if(!was_applied&&!pre_saved&&!game_known) {
            RECT current{};
            if(GetClipCursor(&current)) {
                RECT desktop{GetSystemMetrics(SM_XVIRTUALSCREEN),GetSystemMetrics(SM_YVIRTUALSCREEN),0,0};
                desktop.right=desktop.left+GetSystemMetrics(SM_CXVIRTUALSCREEN);
                desktop.bottom=desktop.top+GetSystemMetrics(SM_CYVIRTUALSCREEN);
                pre_saved=true;pre_rect=current;
                pre_active=(current.right-current.left)<(desktop.right-desktop.left)||
                           (current.bottom-current.top)<(desktop.bottom-desktop.top);
                std::scoped_lock lock(s.mutex);
                s.pre_confine_clip_saved=true;s.pre_confine_clip_active=pre_active;s.pre_confine_clip=pre_rect;
            }
        }
        const RECT* requested=game_known?(game_null?nullptr:&game_rect)
            :(pre_saved&&pre_active?&pre_rect:nullptr);
        const RECT target=clamp_clip_to_window(requested,client);
        RECT current{};
        if(!GetClipCursor(&current)||!rect_contained_in(current,target)||!same_rect(client,prev_client))
            ClipCursor(&target);
        std::scoped_lock lock(s.mutex);
        if(!s.open&&s.phase==CapturePhase::idle&&s.confine_cursor&&s.session_focused) {
            s.confine_applied=true;s.confine_window=window;s.confine_client_rect=client;
        }
    } else if(was_applied) {
        if(!is_fg)ClipCursor(nullptr);
        else if(game_known)ClipCursor(game_null?nullptr:&game_rect);
        else if(pre_saved&&pre_active)ClipCursor(&pre_rect);
        else ClipCursor(nullptr);
        std::scoped_lock lock(s.mutex);
        s.confine_applied=false;s.confine_window=nullptr;s.confine_client_rect={};
        s.pre_confine_clip_saved=false;s.pre_confine_clip_active=false;
    }
}

unsigned key_code(const RAWKEYBOARD& key) {
    unsigned code=key.VKey;
    if(code==VK_SHIFT)code=MapVirtualKeyW(key.MakeCode,MAPVK_VSC_TO_VK_EX);
    if(code==VK_CONTROL)code=(key.Flags&RI_KEY_E0)?VK_RCONTROL:VK_LCONTROL;
    if(code==VK_MENU)code=(key.Flags&RI_KEY_E0)?VK_RMENU:VK_LMENU;
    return code;
}
void text_locked(State& s,unsigned value) {
    if(value>=0xD800&&value<=0xDBFF){s.high_surrogate=wchar_t(value);return;}
    if(value>=0xDC00&&value<=0xDFFF&&s.high_surrogate){
        value=0x10000+((unsigned(s.high_surrogate)-0xD800)<<10)+(value-0xDC00);
    }
    s.high_surrogate=0;
    if(value>=32&&value<=0x10FFFF)event_locked(s,{OverlayMenuInputEventKind::text,0,0,value});
}
bool key_locked(State& s,unsigned code,bool down) {
    if(code>=256)return false;
    bool changed=s.keyboard.down[code]!=down;
    const auto keys=autonomous::keybinds();
    const auto chord=keys.bindings[KeybindAction::open_interface];
    const bool shortcut=!keys.suspended && code==chord.key && keybind_matches(chord,[&](unsigned k){return k==code?down:(physical_key(int(k))&0x8000)!=0;});
    bool suppress=s.keyboard.event(code,down,s.open||shortcut);
    if(s.open&&changed)event_locked(s,{OverlayMenuInputEventKind::key,0,0,code,down});
    return suppress;
}
RawDecision process_raw_locked(State& s,HRAWINPUT handle,const RAWINPUT& raw) {
    if(s.owners.empty())return {handle};
    // A mod may read input without forwarding WM_INPUT to our WndProc.
    // Deduplicate only within our exact message dispatch: Windows recycles
    // HRAWINPUT values, so retaining one outside it can freeze later packets.
    const bool cache=handle && handle==current_raw_message;
    if(cache)for(const auto& cached:s.decisions)if(cached.handle==handle)return cached;
    RawDecision decision{handle};bool open=blocking_locked(s);
    if(raw.header.dwType==RIM_TYPEKEYBOARD) {
        auto code=key_code(raw.data.keyboard);bool down=!(raw.data.keyboard.Flags&RI_KEY_BREAK);
        // State from background INPUTSINK packets is never given to the menu.
        if(open)decision.suppress=key_locked(s,code,down);
        else if(code<256)decision.suppress=s.keyboard.event(code,down,false);
    } else if(raw.header.dwType==RIM_TYPEMOUSE) {
        const auto& mouse=raw.data.mouse;
        if(open) {
            s.raw_mouse_seen=true;
            if(mouse.usFlags&MOUSE_MOVE_ABSOLUTE)s.cursor.absolute(float(mouse.lLastX),float(mouse.lLastY));
            else s.cursor.relative(float(mouse.lLastX),float(mouse.lLastY));
            position_locked(s);decision.suppress=true;
            if(mouse.usButtonFlags&RI_MOUSE_WHEEL)event_locked(s,{OverlayMenuInputEventKind::wheel,0,float(SHORT(mouse.usButtonData))/WHEEL_DELTA});
            if(mouse.usButtonFlags&RI_MOUSE_HWHEEL)event_locked(s,{OverlayMenuInputEventKind::wheel,float(SHORT(mouse.usButtonData))/WHEEL_DELTA,0});
        } else if(!(mouse.usFlags&MOUSE_MOVE_ABSOLUTE)&&(mouse.lLastX!=0||mouse.lLastY!=0)) {
            autonomous::note_mouse_motion(float(mouse.lLastX),float(mouse.lLastY),true);
        }
        for(unsigned i=0;i<5;++i) {
            const USHORT press=USHORT(1u<<(i*2)),release=USHORT(2u<<(i*2));
            if(mouse.usButtonFlags&press){
                bool changed=!s.mouse.down[i];s.mouse.event(i,true,open);
                if(open&&changed)event_locked(s,{OverlayMenuInputEventKind::mouse_button,0,0,i,true});
            }
            if(mouse.usButtonFlags&release){
                bool changed=s.mouse.down[i];bool blocked=s.mouse.event(i,false,open);
                if(!blocked)decision.allowed_mouse_ups|=release;
                if(open&&changed)event_locked(s,{OverlayMenuInputEventKind::mouse_button,0,0,i,false});
            }
        }
        if(!open&&decision.allowed_mouse_ups!=mouse.usButtonFlags)
            decision.suppress=false;
    }
    if(cache)s.decisions[s.decision_cursor++%s.decisions.size()]=decision;
    return decision;
}
void sanitize(RAWINPUT& raw,const RawDecision& decision) {
    if(!decision.suppress)return;
    if(raw.header.dwType==RIM_TYPEMOUSE) {
        raw.data.mouse={};raw.data.mouse.usButtonFlags=decision.allowed_mouse_ups;
    } else if(raw.header.dwType==RIM_TYPEKEYBOARD) {
        raw.data.keyboard={};raw.data.keyboard.Flags=RI_KEY_BREAK;raw.data.keyboard.Message=WM_KEYUP;
    }
}
UINT WINAPI hooked_raw_data(HRAWINPUT handle,UINT command,void* data,UINT* size,UINT header_size) {
    auto& s=state();UINT result=s.raw_data.stdcall<UINT>(handle,command,data,size,header_size);
    if(!bypass_depth&&command==RID_INPUT&&data&&result!=UINT(-1)&&result>=sizeof(RAWINPUTHEADER)&&header_size==sizeof(RAWINPUTHEADER)) {
        auto& raw=*static_cast<RAWINPUT*>(data);
        if((raw.header.dwType==RIM_TYPEMOUSE&&result>=offsetof(RAWINPUT,data)+sizeof(RAWMOUSE))||
           (raw.header.dwType==RIM_TYPEKEYBOARD&&result>=offsetof(RAWINPUT,data)+sizeof(RAWKEYBOARD))) {
            std::scoped_lock lock(s.mutex);sanitize(raw,process_raw_locked(s,handle,raw));
        }
    }
    return result;
}
UINT WINAPI hooked_raw_buffer(RAWINPUT* data,UINT* size,UINT header_size) {
    auto& s=state();UINT capacity=size?*size:0;
    UINT result=s.raw_buffer.stdcall<UINT>(data,size,header_size);
    if(!bypass_depth&&data&&result!=UINT(-1)&&header_size==sizeof(RAWINPUTHEADER)) {
        overlay_input_detail::reduce_raw_buffer(data,capacity,result);
    }
    return result;
}
BOOL WINAPI hooked_register(const RAWINPUTDEVICE* devices,UINT count,UINT size) {
    auto& s=state();
    if(bypass_depth||!devices||size!=sizeof(RAWINPUTDEVICE))return s.register_raw.stdcall<BOOL>(devices,count,size);
    std::vector<RAWINPUTDEVICE> pass;bool intercepted=false;
    {std::scoped_lock lock(s.mutex);
        bool block=blocking_locked(s)&&s.capture.ready;
        for(unsigned i=0;i<count;++i) {
            int slot=raw_slot(devices[i]);
            if(slot>=0&&s.capture.ready){
                // During posted close/focus loss, preserve newer game requests
                // too. They pass immediately and are not overwritten by the
                // older saved registration when the HWND thread retires us.
                s.capture.deferred_raw[slot]=true;s.capture.requested_raw[slot]=devices[i];
                if(block){intercepted=true;continue;}
            }
            pass.push_back(devices[i]);
        }
    }
    if(!pass.empty())return s.register_raw.stdcall<BOOL>(pass.data(),UINT(pass.size()),size);
    return intercepted?TRUE:s.register_raw.stdcall<BOOL>(devices,count,size);
}
BOOL WINAPI hooked_set_pos(int x,int y){auto& s=state();if(bypass_depth)return s.set_pos.stdcall<BOOL>(x,y);{std::scoped_lock lock(s.mutex);if(blocking_locked(s))return TRUE;}return s.set_pos.stdcall<BOOL>(x,y);}
BOOL WINAPI hooked_get_pos(POINT* point){auto& s=state();if(bypass_depth)return s.get_pos.stdcall<BOOL>(point);{std::scoped_lock lock(s.mutex);if(point&&blocking_locked(s)){*point=s.stable_cursor;return TRUE;}}return s.get_pos.stdcall<BOOL>(point);}
BOOL WINAPI hooked_set_physical(int x,int y){auto& s=state();if(bypass_depth)return s.set_physical.stdcall<BOOL>(x,y);{std::scoped_lock lock(s.mutex);if(blocking_locked(s))return TRUE;}return s.set_physical.stdcall<BOOL>(x,y);}
BOOL WINAPI hooked_get_physical(POINT* point){auto& s=state();if(bypass_depth)return s.get_physical.stdcall<BOOL>(point);{std::scoped_lock lock(s.mutex);if(point&&blocking_locked(s)){*point=s.stable_physical_cursor;return TRUE;}}return s.get_physical.stdcall<BOOL>(point);}
BOOL WINAPI hooked_clip(const RECT* rect){
    auto& s=state();
    if(bypass_depth)return s.clip.stdcall<BOOL>(rect);
    bool confine_now{};HWND confine_hwnd{};
    {std::scoped_lock lock(s.mutex);
        if(blocking_locked(s)&&s.capture.ready){
            s.capture.deferred_clip=true;s.capture.deferred_clip_null=!rect;
            if(rect)s.capture.requested_clip=*rect;return TRUE;
        }
        s.game_clip_known=true;s.game_clip_null=!rect;if(rect)s.game_clip=*rect;
        if(!s.open&&s.phase==CapturePhase::idle&&s.confine_cursor&&s.session_focused){
            confine_hwnd=foreground_owned();
            confine_now=confine_hwnd!=nullptr;
        }
    }
    if(confine_now) {
        RECT client{};
        if(window_client_screen_rect(confine_hwnd,client)) {
            const RECT clamped=clamp_clip_to_window(rect,client);
            const BOOL ok=s.clip.stdcall<BOOL>(&clamped);
            if(ok) {
                std::scoped_lock lock(s.mutex);
                if(!s.open&&s.phase==CapturePhase::idle&&s.confine_cursor&&s.session_focused) {
                    s.confine_applied=true;s.confine_window=confine_hwnd;s.confine_client_rect=client;
                }
            }
            return ok;
        }
    }
    return s.clip.stdcall<BOOL>(rect);
}
HWND WINAPI hooked_set_capture(HWND window){auto& s=state();if(bypass_depth)return s.set_capture.stdcall<HWND>(window);{std::scoped_lock lock(s.mutex);if(blocking_locked(s)&&s.capture.ready){HWND previous=s.capture.deferred_capture?s.capture.requested_capture:s.capture.saved_capture;s.capture.deferred_capture=true;s.capture.requested_capture=window;return previous;}}return s.set_capture.stdcall<HWND>(window);}
BOOL WINAPI hooked_release_capture(){auto& s=state();if(bypass_depth)return s.release_capture.stdcall<BOOL>();{std::scoped_lock lock(s.mutex);if(blocking_locked(s)&&s.capture.ready){s.capture.deferred_capture=true;s.capture.requested_capture=nullptr;return TRUE;}}return s.release_capture.stdcall<BOOL>();}
SHORT WINAPI hooked_async_key(int key){auto& s=state();if(bypass_depth)return s.async_key.stdcall<SHORT>(key);{std::scoped_lock lock(s.mutex);if(blocking_locked(s))return 0;}return s.async_key.stdcall<SHORT>(key);}
SHORT WINAPI hooked_key_state(int key){auto& s=state();if(bypass_depth)return s.key_state.stdcall<SHORT>(key);{std::scoped_lock lock(s.mutex);if(blocking_locked(s))return 0;}return s.key_state.stdcall<SHORT>(key);}
BOOL WINAPI hooked_keyboard_state(BYTE* keys){auto& s=state();if(bypass_depth)return s.keyboard_state.stdcall<BOOL>(keys);{std::scoped_lock lock(s.mutex);if(keys&&blocking_locked(s)){std::memset(keys,0,256);return TRUE;}}return s.keyboard_state.stdcall<BOOL>(keys);}
unsigned direct_kind(void* device) {
    auto& s=state();{std::scoped_lock lock(s.mutex);if(auto found=s.direct_kind.find(device);found!=s.direct_kind.end())return found->second;}
    // GetCapabilities has the same ABI for A/W interfaces and custom formats.
    // Device type is authoritative; buffer length is never a type heuristic.
    auto** table=*reinterpret_cast<void***>(device);
    using Caps=HRESULT(STDMETHODCALLTYPE*)(void*,DIDEVCAPS*);
    DIDEVCAPS caps{};caps.dwSize=sizeof(caps);
    unsigned kind{};
    if(SUCCEEDED(reinterpret_cast<Caps>(table[3])(device,&caps))) {
        unsigned type=GET_DIDEVICE_TYPE(caps.dwDevType);
        if(type==DI8DEVTYPE_MOUSE)kind=1;
        if(type==DI8DEVTYPE_KEYBOARD)kind=2;
    }
    {std::scoped_lock lock(s.mutex);if(s.direct_kind.size()<256)s.direct_kind[device]=kind;}
    return kind;
}
template<unsigned Index> HRESULT STDMETHODCALLTYPE direct_state(void* device,DWORD bytes,void* data) {
    auto& s=state();auto result=s.direct[Index].get_state.stdcall<HRESULT>(device,bytes,data);
    if(!bypass_depth&&SUCCEEDED(result)&&data) {
        const unsigned kind=direct_kind(device);
        if(kind) {
            bool blocked{};
            {std::scoped_lock lock(s.mutex);blocked=blocking_locked(s);if(blocked)std::memset(data,0,bytes);}
            if(!blocked&&kind==1&&(bytes==sizeof(DIMOUSESTATE)||bytes==sizeof(DIMOUSESTATE2))) {
                const auto* ms=static_cast<const DIMOUSESTATE*>(data);
                if(ms->lX!=0||ms->lY!=0)autonomous::note_mouse_motion(float(ms->lX),float(ms->lY),true);
            }
        }
    }
    return result;
}
template<unsigned Index> HRESULT STDMETHODCALLTYPE direct_data(void* device,DWORD stride,DIDEVICEOBJECTDATA* data,DWORD* count,DWORD flags) {
    auto& s=state();DWORD capacity=count?*count:0;
    auto result=s.direct[Index].get_data.stdcall<HRESULT>(device,stride,data,count,flags);
    if(!bypass_depth&&SUCCEEDED(result)&&count&&direct_kind(device)&&data&&
       stride>=offsetof(DIDEVICEOBJECTDATA,dwSequence)+sizeof(DWORD)&&stride<4096&&*count<=capacity&&*count<65536) {
        const DWORD received=*count;
        std::vector<bool> buttons(received);
        auto** table=*reinterpret_cast<void***>(device);
        using ObjectInfo=HRESULT(STDMETHODCALLTYPE*)(void*,void*,DWORD,DWORD);
        auto object_info=reinterpret_cast<ObjectInfo>(table[14]);
        for(DWORD i=0;i<received;++i) {
            auto* event=reinterpret_cast<DIDEVICEOBJECTDATA*>(reinterpret_cast<BYTE*>(data)+std::size_t(i)*stride);
            DIDEVICEOBJECTINSTANCEW info{};info.dwSize=sizeof(info);
            HRESULT described=object_info(device,&info,event->dwOfs,DIPH_BYOFFSET);
            DWORD type=info.dwType;
            if(FAILED(described)) {
                DIDEVICEOBJECTINSTANCEA ansi{};ansi.dwSize=sizeof(ansi);
                described=object_info(device,&ansi,event->dwOfs,DIPH_BYOFFSET);type=ansi.dwType;
            }
            buttons[i]=SUCCEEDED(described)&&(DIDFT_GETTYPE(type)&DIDFT_BUTTON)!=0;
        }
        std::scoped_lock lock(s.mutex);bool open=blocking_locked(s);
        // PEEK reads cannot transfer press ownership. Run the exact ordered
        // filter against a copy and commit only when the native queue advances.
        auto working=s.direct_buttons[device];DWORD kept{};
        for(DWORD i=0;i<received;++i) {
            auto* event=reinterpret_cast<DIDEVICEOBJECTDATA*>(reinterpret_cast<BYTE*>(data)+std::size_t(i)*stride);
            bool suppress=buttons[i]?working.suppress(event->dwOfs,(event->dwData&0x80)!=0,open):open;
            if(!suppress) {
                if(kept!=i)std::memmove(reinterpret_cast<BYTE*>(data)+std::size_t(kept)*stride,event,stride);
                ++kept;
            }
        }
        if(!(flags&DIGDD_PEEK))s.direct_buttons[device]=std::move(working);
        if(kept<received)std::memset(reinterpret_cast<BYTE*>(data)+std::size_t(kept)*stride,0,std::size_t(received-kept)*stride);
        *count=kept;
    }
    return result;
}
template<unsigned Index> ULONG STDMETHODCALLTYPE direct_release(void* device) {
    auto& s=state();auto count=s.direct[Index].release.stdcall<ULONG>(device);
    if(!count){std::scoped_lock lock(s.mutex);s.direct_kind.erase(device);s.direct_buttons.erase(device);}return count;
}
HMODULE find_system_dinput8_module() {
    // Resolve Windows' real dinput8.dll by full system path so game-folder
    // dinput8.dll proxies (e.g. VR mods, ASI loaders) are never invoked or
    // inline-hooked instead of system DirectInput.
    static const auto paths=[]() {
        std::vector<std::wstring> result;
        auto add=[&](UINT(WINAPI* query)(LPWSTR,UINT)) {
            wchar_t dir[MAX_PATH]{};
            const UINT len=query(dir,MAX_PATH);
            if(len==0||len>=MAX_PATH)return;
            std::wstring full(dir,len);
            if(!full.empty()&&full.back()!=L'\\'&&full.back()!=L'/')full.push_back(L'\\');
            full+=L"dinput8.dll";
            if(std::find(result.begin(),result.end(),full)==result.end())result.push_back(std::move(full));
        };
#if defined(_M_IX86)
        add(GetSystemWow64DirectoryW);
#endif
        add(GetSystemDirectoryW);
        return result;
    }();
    for(const auto& path:paths) {
        if(HMODULE module=GetModuleHandleW(path.c_str()))return module;
    }
    return nullptr;
}
void discover_direct_input() {
    auto& s=state();HMODULE module=find_system_dinput8_module();if(!module)return;
    std::scoped_lock install(s.install_mutex);if(s.direct_module==module)return;
    using Factory=HRESULT(WINAPI*)(HINSTANCE,DWORD,REFIID,void**,IUnknown*);
    auto factory=reinterpret_cast<Factory>(GetProcAddress(module,"DirectInput8Create"));if(!factory)return;
    constexpr GUID iid_w{0xbf798031,0x483a,0x4da2,{0xaa,0x99,0x5d,0x64,0xed,0x36,0x97,0x00}};
    constexpr GUID iid_a{0xbf798030,0x483a,0x4da2,{0xaa,0x99,0x5d,0x64,0xed,0x36,0x97,0x00}};
    constexpr GUID mouse_guid{0x6f1d2b60,0xd5a0,0x11cf,{0xbf,0xc7,0x44,0x45,0x53,0x54,0x00,0x00}};
    constexpr GUID keyboard_guid{0x6f1d2b61,0xd5a0,0x11cf,{0xbf,0xc7,0x44,0x45,0x53,0x54,0x00,0x00}};
    const std::array<void*,8> replacements_state{reinterpret_cast<void*>(direct_state<0>),reinterpret_cast<void*>(direct_state<1>),reinterpret_cast<void*>(direct_state<2>),reinterpret_cast<void*>(direct_state<3>),reinterpret_cast<void*>(direct_state<4>),reinterpret_cast<void*>(direct_state<5>),reinterpret_cast<void*>(direct_state<6>),reinterpret_cast<void*>(direct_state<7>)};
    const std::array<void*,8> replacements_data{reinterpret_cast<void*>(direct_data<0>),reinterpret_cast<void*>(direct_data<1>),reinterpret_cast<void*>(direct_data<2>),reinterpret_cast<void*>(direct_data<3>),reinterpret_cast<void*>(direct_data<4>),reinterpret_cast<void*>(direct_data<5>),reinterpret_cast<void*>(direct_data<6>),reinterpret_cast<void*>(direct_data<7>)};
    const std::array<void*,8> replacements_release{reinterpret_cast<void*>(direct_release<0>),reinterpret_cast<void*>(direct_release<1>),reinterpret_cast<void*>(direct_release<2>),reinterpret_cast<void*>(direct_release<3>),reinterpret_cast<void*>(direct_release<4>),reinterpret_cast<void*>(direct_release<5>),reinterpret_cast<void*>(direct_release<6>),reinterpret_cast<void*>(direct_release<7>)};
    bool any{};
    for(const GUID& iid:{iid_w,iid_a}) {
        IDirectInput8W* input{};
        if(FAILED(factory(GetModuleHandleW(nullptr),DIRECTINPUT_VERSION,iid,reinterpret_cast<void**>(&input),nullptr))||!input)continue;
        // CreateDevice's signature and vtable slot are identical for A/W.
        for(const GUID& guid:{mouse_guid,keyboard_guid}) {
            IDirectInputDevice8W* device{};
            if(FAILED(input->CreateDevice(guid,&device,nullptr))||!device)continue;
            auto** table=*reinterpret_cast<void***>(device);
            for(unsigned i=0;i<s.direct.size();++i) {
                auto& hook=s.direct[i];
                if(hook.state_entry==table[9]){any=true;break;}
                if(hook.state_entry)continue;
                hook.state_entry=table[9];hook.data_entry=table[10];hook.release_entry=table[2];
                hook.get_state=safetyhook::create_inline(table[9],replacements_state[i],SafetyHookInline::StartDisabled);
                if(hook.get_state&&hook.get_state.enable())any=true;
                // A/W devices may share the buffered/release function while
                // using different state functions. Never hook the same entry twice.
                bool data_seen=false,release_seen=false;
                for(unsigned previous=0;previous<i;++previous){data_seen|=s.direct[previous].data_entry==table[10];release_seen|=s.direct[previous].release_entry==table[2];}
                if(!data_seen){hook.get_data=safetyhook::create_inline(table[10],replacements_data[i],SafetyHookInline::StartDisabled);if(hook.get_data)(void)hook.get_data.enable();}
                if(!release_seen){hook.release=safetyhook::create_inline(table[2],replacements_release[i],SafetyHookInline::StartDisabled);if(hook.release)(void)hook.release.enable();}
                break;
            }
            device->Release();
        }
        input->Release();
    }
    if(any) {
        HMODULE pinned{};GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_PIN,reinterpret_cast<LPCWSTR>(factory),&pinned);
        s.direct_module=module;
    }
}
bool try_hook_set_pos_locked(State& s,HMODULE user) {
    if(s.set_pos)return true;
    auto* entry=reinterpret_cast<const BYTE*>(GetProcAddress(user,"SetCursorPos"));
    if(!entry)return false;
    // REFramework patches byte 0 of SetCursorPos to 0xC3 (ret) while its UI is
    // open and restores that single byte when closed. Installing a 5-byte E9
    // jump over 0xC3 would be corrupted when REFramework restores byte 0.
    if(*entry==0xC3) {
        std::scoped_lock lock(s.mutex);
        s.diag_flags|=kDiagSetCursorPatchedC3;s.set_pos_deferred=true;
        return false;
    }
    s.set_pos=safetyhook::create_inline(const_cast<BYTE*>(entry),reinterpret_cast<void*>(hooked_set_pos),SafetyHookInline::StartDisabled);
    if(!s.set_pos||!s.set_pos.enable()){s.set_pos={};return false;}
    std::scoped_lock lock(s.mutex);
    s.hook_mask|=(1ULL<<3);s.set_pos_deferred=false;
    return true;
}
void install_hooks() {
    auto& s=state();std::scoped_lock install(s.install_mutex);
    if(s.hooks_ready)return;
    HMODULE user=GetModuleHandleW(L"user32.dll");if(!user)return;
    std::uint64_t mask{};
    auto hook=[&](unsigned bit,SafetyHookInline& destination,const char* name,void* replacement) {
        if(destination){mask|=(1ULL<<bit);return true;}
        void* entry=reinterpret_cast<void*>(GetProcAddress(user,name));if(!entry)return false;
        destination=safetyhook::create_inline(entry,replacement,SafetyHookInline::StartDisabled);
        if(!destination||!destination.enable()){destination={};return false;}
        mask|=(1ULL<<bit);return true;
    };
    // Attempt every hook independently (never short-circuit) so a single
    // mod-patched or busy API cannot permanently disable the headset menu.
    hook(0,s.raw_data,"GetRawInputData",reinterpret_cast<void*>(hooked_raw_data));
    hook(1,s.raw_buffer,"GetRawInputBuffer",reinterpret_cast<void*>(hooked_raw_buffer));
    hook(2,s.register_raw,"RegisterRawInputDevices",reinterpret_cast<void*>(hooked_register));
    if(try_hook_set_pos_locked(s,user))mask|=(1ULL<<3);
    hook(4,s.get_pos,"GetCursorPos",reinterpret_cast<void*>(hooked_get_pos));
    hook(5,s.clip,"ClipCursor",reinterpret_cast<void*>(hooked_clip));
    hook(6,s.set_capture,"SetCapture",reinterpret_cast<void*>(hooked_set_capture));
    hook(7,s.release_capture,"ReleaseCapture",reinterpret_cast<void*>(hooked_release_capture));
    hook(8,s.async_key,"GetAsyncKeyState",reinterpret_cast<void*>(hooked_async_key));
    hook(9,s.key_state,"GetKeyState",reinterpret_cast<void*>(hooked_key_state));
    hook(10,s.keyboard_state,"GetKeyboardState",reinterpret_cast<void*>(hooked_keyboard_state));
    // On Windows 11 SetPhysicalCursorPos/GetPhysicalCursorPos can alias
    // SetCursorPos/GetCursorPos to the exact same export address; never
    // double-hook an aliased entry or hook over a 0xC3 patch.
    void* set_pos_entry=reinterpret_cast<void*>(GetProcAddress(user,"SetCursorPos"));
    void* set_phys_entry=reinterpret_cast<void*>(GetProcAddress(user,"SetPhysicalCursorPos"));
    if(set_phys_entry&&set_phys_entry!=set_pos_entry&&*reinterpret_cast<const BYTE*>(set_phys_entry)!=0xC3)
        hook(11,s.set_physical,"SetPhysicalCursorPos",reinterpret_cast<void*>(hooked_set_physical));
    void* get_pos_entry=reinterpret_cast<void*>(GetProcAddress(user,"GetCursorPos"));
    void* get_phys_entry=reinterpret_cast<void*>(GetProcAddress(user,"GetPhysicalCursorPos"));
    if(get_phys_entry&&get_phys_entry!=get_pos_entry)
        hook(12,s.get_physical,"GetPhysicalCursorPos",reinterpret_cast<void*>(hooked_get_physical));
    {std::scoped_lock lock(s.mutex);s.hook_mask|=mask;s.hooks_ready=true;}
}

LRESULT CALLBACK window_proc(HWND window,UINT message,WPARAM wp,LPARAM lp) {
    if(window_dispatch_detail::defer_foreign_probe(window,message,wp,lp,
        window_dispatch_detail::alanwake_process()))return 0;
    WindowDispatch dispatch;
    auto& s=state();WindowProcedureEntry entry{};bool open{},has_owners{},owns_capture{};
    {std::scoped_lock lock(s.mutex);
        auto found=s.procedures.find(window);
        if(found!=s.procedures.end())entry=found->second;
        open=s.open&&s.target==window;has_owners=!s.owners.empty();
        owns_capture=s.capture.owns_capture;
    }
    // If a downstream hook (e.g. REFramework's WindowsMessageHook) still chains
    // back to us after we re-attached at the head, forward straight to `base`.
    if(is_forwarded_cycle(window,message,wp,lp)) {
        return entry.base?CallWindowProcW(entry.base,window,message,wp,lp):DefWindowProcW(window,message,wp,lp);
    }
    auto forward=[&]() -> LRESULT {
        if(!entry.current)return DefWindowProcW(window,message,wp,lp);
        ForwardScope scope(window,message,wp,lp);
        return CallWindowProcW(entry.current,window,message,wp,lp);
    };
    if(message==control_message&&wp==control_cookie){service_capture(window,std::uint64_t(lp));return 0;}
    if(message==control_message&&wp==confine_cookie){service_confinement(window);return 0;}
    if(!has_owners){
        if(message==WM_NCDESTROY){std::scoped_lock lock(s.mutex);s.procedures.erase(window);}
        WNDPROC passthrough=entry.base?entry.base:entry.current;
        return passthrough?CallWindowProcW(passthrough,window,message,wp,lp):DefWindowProcW(window,message,wp,lp);
    }
    if(message==WM_KILLFOCUS||(message==WM_ACTIVATEAPP&&!wp)||message==WM_CANCELMODE||message==WM_NCDESTROY) {
        if(open){std::scoped_lock lock(s.mutex);s.diag_flags|=kDiagClosedFocusLoss;}
        request_close();
        release_game_confinement_now();
    } else if(message==WM_CAPTURECHANGED&&reinterpret_cast<HWND>(lp)!=window&&owns_capture) {
        if(open){std::scoped_lock lock(s.mutex);s.diag_flags|=kDiagClosedCaptureChanged;}
        request_close();
    } else if(message==WM_SETFOCUS||(message==WM_ACTIVATEAPP&&wp)) {
        bool should_confine{};
        {std::scoped_lock lock(s.mutex);should_confine=!s.open&&s.phase==CapturePhase::idle&&s.confine_cursor&&s.session_focused;}
        if(should_confine)PostMessageW(window,control_message,confine_cookie,0);
    } else if(message==WM_MOVE||message==WM_SIZE||message==WM_WINDOWPOSCHANGED) {
        bool refresh{};
        {std::scoped_lock lock(s.mutex);
            refresh=(s.open&&s.phase==CapturePhase::active&&s.target==window)||
                    (s.confine_applied&&s.confine_window==window);
        }
        if(refresh)PostMessageW(window,control_message,confine_cookie,0);
    }
    if(message==WM_INPUT) {
        struct RawMessageScope {
            HRAWINPUT previous{current_raw_message};
            explicit RawMessageScope(HRAWINPUT value){current_raw_message=value;}
            ~RawMessageScope(){current_raw_message=previous;}
        } raw_scope(reinterpret_cast<HRAWINPUT>(lp));
        RawDecision decision{};UINT size{};
        {Bypass bypass;GetRawInputData(reinterpret_cast<HRAWINPUT>(lp),RID_INPUT,nullptr,&size,sizeof(RAWINPUTHEADER));}
        if(size>=sizeof(RAWINPUTHEADER)&&size<1024*1024) {
            std::vector<BYTE> bytes(size);UINT available=size;
            UINT read{};{Bypass bypass;read=GetRawInputData(reinterpret_cast<HRAWINPUT>(lp),RID_INPUT,bytes.data(),&available,sizeof(RAWINPUTHEADER));}
            if(read!=UINT(-1)&&read==size&&available==size&&
               ((reinterpret_cast<const RAWINPUT*>(bytes.data())->header.dwType==RIM_TYPEMOUSE&&size>=offsetof(RAWINPUT,data)+sizeof(RAWMOUSE))||
                (reinterpret_cast<const RAWINPUT*>(bytes.data())->header.dwType==RIM_TYPEKEYBOARD&&size>=offsetof(RAWINPUT,data)+sizeof(RAWKEYBOARD)))) {
                auto& raw=*reinterpret_cast<const RAWINPUT*>(bytes.data());
                std::scoped_lock lock(s.mutex);decision=process_raw_locked(s,reinterpret_cast<HRAWINPUT>(lp),raw);
                // NOLEGACY keyboard registration has no WM_CHAR. Translate with
                // the actual HWND thread layout; flags=4 leaves dead-key state.
                if(blocking_locked(s)&&raw.header.dwType==RIM_TYPEKEYBOARD&&!(raw.data.keyboard.Flags&RI_KEY_BREAK)&&
                   s.capture.had_raw[1]&&(s.capture.saved_raw[1].dwFlags&RIDEV_NOLEGACY)) {
                    BYTE keys[256]{};for(unsigned k=0;k<256;++k)if(s.keyboard.down[k])keys[k]=0x80;
                    wchar_t text[8]{};int length=ToUnicodeEx(raw.data.keyboard.VKey,raw.data.keyboard.MakeCode,keys,text,8,4,GetKeyboardLayout(0));
                    for(int i=0;i<length;++i)text_locked(s,unsigned(text[i]));
                }
            }
        }
        // A game-held keyboard/mouse release must reach its own input handler.
        bool allowed_release=!decision.suppress||decision.allowed_mouse_ups!=0;
        LRESULT result=open&&!allowed_release?DefWindowProcW(window,message,wp,lp):forward();
        {std::scoped_lock lock(s.mutex);for(auto& cached:s.decisions)if(cached.handle==reinterpret_cast<HRAWINPUT>(lp))cached={};}
        return result;
    }
    bool consume=false,toggle=false,close=false;
    {std::scoped_lock lock(s.mutex);
        bool active=s.target==window&&blocking_locked(s);
        if(message==WM_KEYDOWN||message==WM_SYSKEYDOWN||message==WM_KEYUP||message==WM_SYSKEYUP) {
            unsigned code=unsigned(wp);bool down=message==WM_KEYDOWN||message==WM_SYSKEYDOWN;
            if(code==VK_SHIFT)code=MapVirtualKeyW((lp>>16)&0xFF,MAPVK_VSC_TO_VK_EX);
            if(code==VK_CONTROL)code=(lp&(1LL<<24))?VK_RCONTROL:VK_LCONTROL;
            if(code==VK_MENU)code=(lp&(1LL<<24))?VK_RMENU:VK_LMENU;
            consume=key_locked(s,code,down);
            const auto keys=autonomous::keybinds();const auto chord=keys.bindings[KeybindAction::open_interface];
            if(code==chord.key){
                const bool matched=keybind_matches(chord,[&](unsigned k){return k==code?down:(physical_key(int(k))&0x8000)!=0;});
                if(matched&&!s.toggle_latched&&!keys.suspended){toggle=true;s.diag_flags|=kDiagToggleWndProc;}
                s.toggle_latched=matched;
            }
            if(code==VK_ESCAPE){if(down&&!s.esc_latched&&active)close=true;s.esc_latched=down;}
        } else if(active&&(message==WM_CHAR||message==WM_UNICHAR)) {
            if(message==WM_UNICHAR&&wp==UNICODE_NOCHAR)return TRUE;
            text_locked(s,unsigned(wp));consume=true;
        } else if(message==WM_MOUSEMOVE) {
            if(active) {
                if(!s.raw_mouse_seen){RECT rect{};GetClientRect(window,&rect);s.cursor.client(float(GET_X_LPARAM(lp)),float(GET_Y_LPARAM(lp)),float(rect.right),float(rect.bottom));position_locked(s);}consume=true;
            } else {
                static int prev_x=0,prev_y=0;static bool prev_valid=false;
                const int cx=GET_X_LPARAM(lp),cy=GET_Y_LPARAM(lp);
                if(prev_valid&&(cx!=prev_x||cy!=prev_y))
                    autonomous::note_mouse_motion(float(cx-prev_x),float(cy-prev_y),false);
                prev_x=cx;prev_y=cy;prev_valid=true;
            }
        } else if(message==WM_LBUTTONDOWN||message==WM_LBUTTONUP||message==WM_RBUTTONDOWN||message==WM_RBUTTONUP||
            message==WM_MBUTTONDOWN||message==WM_MBUTTONUP||message==WM_XBUTTONDOWN||message==WM_XBUTTONUP||
            message==WM_LBUTTONDBLCLK||message==WM_RBUTTONDBLCLK||message==WM_MBUTTONDBLCLK||message==WM_XBUTTONDBLCLK) {
            unsigned button=message==WM_LBUTTONDOWN||message==WM_LBUTTONUP||message==WM_LBUTTONDBLCLK?0:
                message==WM_RBUTTONDOWN||message==WM_RBUTTONUP||message==WM_RBUTTONDBLCLK?1:
                message==WM_MBUTTONDOWN||message==WM_MBUTTONUP||message==WM_MBUTTONDBLCLK?2:GET_XBUTTON_WPARAM(wp)==XBUTTON1?3:4;
            bool down=message!=WM_LBUTTONUP&&message!=WM_RBUTTONUP&&message!=WM_MBUTTONUP&&message!=WM_XBUTTONUP;
            bool changed=s.mouse.down[button]!=down;consume=s.mouse.event(button,down,active);
            if(active&&changed)event_locked(s,{OverlayMenuInputEventKind::mouse_button,0,0,button,down});
        } else if(active&&(message==WM_MOUSEWHEEL||message==WM_MOUSEHWHEEL)) {
            // Raw wheel is authoritative when present, legacy otherwise.
            if(!s.raw_mouse_seen)event_locked(s,{OverlayMenuInputEventKind::wheel,message==WM_MOUSEHWHEEL?float(GET_WHEEL_DELTA_WPARAM(wp))/WHEEL_DELTA:0,
                message==WM_MOUSEWHEEL?float(GET_WHEEL_DELTA_WPARAM(wp))/WHEEL_DELTA:0});consume=true;
        } else if(active&&(message==WM_SETCURSOR||message==WM_MOUSEACTIVATE))consume=true;
    }
    if(toggle) {
        std::uint64_t owner{};bool current{};{std::scoped_lock lock(s.mutex);current=s.open;if(!s.owners.empty())owner=*s.owners.begin();}
        if(current)request_close();else if(owner)request_open(owner);
        consume=true;
    }
    if(close){request_close();consume=true;}
    if(message==WM_NCDESTROY){std::scoped_lock lock(s.mutex);s.procedures.erase(window);if(s.target==window)s.target=nullptr;}
    if(consume)return message==WM_MOUSEACTIVATE?MA_ACTIVATE:0;
    return forward();
}
ImGuiKey imgui_key(unsigned key) {
    if(key>='0'&&key<='9')return ImGuiKey(ImGuiKey_0+key-'0');
    if(key>='A'&&key<='Z')return ImGuiKey(ImGuiKey_A+key-'A');
    if(key>=VK_F1&&key<=VK_F24)return ImGuiKey(ImGuiKey_F1+key-VK_F1);
    if(key>=VK_NUMPAD0&&key<=VK_NUMPAD9)return ImGuiKey(ImGuiKey_Keypad0+key-VK_NUMPAD0);
    switch(key) {
    case VK_TAB:return ImGuiKey_Tab;case VK_LEFT:return ImGuiKey_LeftArrow;case VK_RIGHT:return ImGuiKey_RightArrow;
    case VK_UP:return ImGuiKey_UpArrow;case VK_DOWN:return ImGuiKey_DownArrow;case VK_PRIOR:return ImGuiKey_PageUp;
    case VK_NEXT:return ImGuiKey_PageDown;case VK_HOME:return ImGuiKey_Home;case VK_END:return ImGuiKey_End;
    case VK_INSERT:return ImGuiKey_Insert;case VK_DELETE:return ImGuiKey_Delete;case VK_BACK:return ImGuiKey_Backspace;
    case VK_SPACE:return ImGuiKey_Space;case VK_RETURN:return ImGuiKey_Enter;case VK_ESCAPE:return ImGuiKey_Escape;
    case VK_LCONTROL:return ImGuiKey_LeftCtrl;case VK_RCONTROL:return ImGuiKey_RightCtrl;
    case VK_LSHIFT:return ImGuiKey_LeftShift;case VK_RSHIFT:return ImGuiKey_RightShift;
    case VK_LMENU:return ImGuiKey_LeftAlt;case VK_RMENU:return ImGuiKey_RightAlt;
    case VK_LWIN:return ImGuiKey_LeftSuper;case VK_RWIN:return ImGuiKey_RightSuper;case VK_APPS:return ImGuiKey_Menu;
    case VK_OEM_1:return ImGuiKey_Semicolon;case VK_OEM_PLUS:return ImGuiKey_Equal;case VK_OEM_COMMA:return ImGuiKey_Comma;
    case VK_OEM_MINUS:return ImGuiKey_Minus;case VK_OEM_PERIOD:return ImGuiKey_Period;case VK_OEM_2:return ImGuiKey_Slash;
    case VK_OEM_3:return ImGuiKey_GraveAccent;case VK_OEM_4:return ImGuiKey_LeftBracket;case VK_OEM_5:return ImGuiKey_Backslash;
    case VK_OEM_6:return ImGuiKey_RightBracket;case VK_OEM_7:return ImGuiKey_Apostrophe;
    case VK_CAPITAL:return ImGuiKey_CapsLock;case VK_SCROLL:return ImGuiKey_ScrollLock;case VK_NUMLOCK:return ImGuiKey_NumLock;
    case VK_SNAPSHOT:return ImGuiKey_PrintScreen;case VK_PAUSE:return ImGuiKey_Pause;
    case VK_DECIMAL:return ImGuiKey_KeypadDecimal;case VK_DIVIDE:return ImGuiKey_KeypadDivide;case VK_MULTIPLY:return ImGuiKey_KeypadMultiply;
    case VK_SUBTRACT:return ImGuiKey_KeypadSubtract;case VK_ADD:return ImGuiKey_KeypadAdd;
    default:return ImGuiKey_None;
    }
}
}
void overlay_input_detail::reduce_raw_buffer(void* data,std::size_t byte_capacity,unsigned packet_count) {
    if(!data||byte_capacity<sizeof(RAWINPUTHEADER))return;
    auto& s=state();std::scoped_lock lock(s.mutex);if(s.owners.empty())return;
    auto* current=static_cast<RAWINPUT*>(data);auto* end=static_cast<BYTE*>(data)+byte_capacity;
    for(unsigned i=0;i<packet_count&&reinterpret_cast<BYTE*>(current)+sizeof(RAWINPUTHEADER)<=end;++i) {
        if(current->header.dwSize<sizeof(RAWINPUTHEADER)||reinterpret_cast<BYTE*>(current)+current->header.dwSize>end)break;
        if((current->header.dwType==RIM_TYPEMOUSE&&current->header.dwSize>=offsetof(RAWINPUT,data)+sizeof(RAWMOUSE))||
           (current->header.dwType==RIM_TYPEKEYBOARD&&current->header.dwSize>=offsetof(RAWINPUT,data)+sizeof(RAWKEYBOARD)))
            sanitize(*current,process_raw_locked(s,nullptr,*current));
        constexpr std::uintptr_t alignment=sizeof(void*);
        auto next=(reinterpret_cast<std::uintptr_t>(current)+current->header.dwSize+alignment-1)&~(alignment-1);
        current=reinterpret_cast<RAWINPUT*>(next);
    }
}
OverlayMenuInput::OverlayMenuInput(){install_hooks();discover_direct_input();auto& s=state();std::scoped_lock lock(s.mutex);owner_=s.next_owner++;s.owners.insert(owner_);}
OverlayMenuInput::~OverlayMenuInput(){
    close();auto& s=state();HWND window{};bool last{};std::uint64_t revision{};
    HWND confine_win{};bool was_confined{};
    {std::scoped_lock lock(s.mutex);
        s.owners.erase(owner_);last=s.owners.empty();
        window=s.capture.window?s.capture.window:s.target;revision=s.revision;
        confine_win=s.confine_window;was_confined=s.confine_applied;
        if(last){s.confine_cursor=false;s.session_focused=true;}
    }
    if(!last)return;
    if(window&&IsWindow(window)&&GetWindowThreadProcessId(window,nullptr)!=GetCurrentThreadId()) {
        DWORD_PTR ignored{};SendMessageTimeoutW(window,control_message,control_cookie,LPARAM(revision),SMTO_ABORTIFHUNG|SMTO_BLOCK,50,&ignored);
    }
    if(window&&GetWindowThreadProcessId(window,nullptr)==GetCurrentThreadId()&&!window_dispatch_depth)service_capture(window,revision);
    if(was_confined) {
        if(confine_win&&IsWindow(confine_win)&&GetWindowThreadProcessId(confine_win,nullptr)==GetCurrentThreadId()&&!window_dispatch_depth)
            service_confinement(confine_win);
        else release_game_confinement_now();
    }
    {std::scoped_lock lock(s.mutex);
        s.confine_applied=false;s.confine_window=nullptr;s.confine_client_rect={};
        s.pre_confine_clip_saved=false;s.pre_confine_clip_active=false;s.pre_confine_clip={};
        s.game_clip_known=false;s.game_clip_null=false;s.game_clip={};
    }
    detach_windows_if_idle();
}
namespace {
void detach_windows_if_idle() {
    auto& s=state();
    std::scoped_lock installation(s.install_mutex);
    std::vector<std::pair<HWND,WindowProcedureEntry>> procedures;
    {std::scoped_lock lock(s.mutex);if(!s.owners.empty()||s.phase!=CapturePhase::idle)return;for(auto pair:s.procedures)procedures.push_back(pair);}
    for(auto [hwnd,entry]:procedures)if(IsWindow(hwnd)&&reinterpret_cast<WNDPROC>(GetWindowLongPtrW(hwnd,GWLP_WNDPROC))==window_proc) {
        SetWindowLongPtrW(hwnd,GWLP_WNDPROC,reinterpret_cast<LONG_PTR>(entry.current));
        if(entry.current==entry.base){std::scoped_lock lock(s.mutex);s.procedures.erase(hwnd);}
    }
    // A later WndProc hook may still chain to us; keep its original procedure
    // record alive and pass through. No game chain is overwritten to unhook it.
}
}
bool OverlayMenuInput::set_open(bool open){if(!open){close();return true;}return request_open(owner_);}
void OverlayMenuInput::close() noexcept {auto& s=state();bool owned{};{std::scoped_lock lock(s.mutex);owned=s.active_owner==owner_||(!s.open&&s.phase!=CapturePhase::idle);}if(owned)request_close();}
void OverlayMenuInput::set_confine_cursor(bool enabled) noexcept {
    auto& s=state();
    bool changed{},was_applied{},in_menu{},focused{};
    HWND prev_win{};
    {std::scoped_lock lock(s.mutex);
        changed=s.confine_cursor!=enabled;
        s.confine_cursor=enabled;
        was_applied=s.confine_applied;prev_win=s.confine_window;
        in_menu=s.open||s.phase!=CapturePhase::idle;
        focused=s.session_focused;
    }
    if(!changed||in_menu)return;
    HWND fg=foreground_owned();
    if(enabled&&focused&&fg) {
        attach(fg);
        dispatch_confinement(fg);
    } else if(!enabled&&was_applied) {
        if(prev_win&&IsWindow(prev_win)&&prev_win==fg)dispatch_confinement(prev_win);
        else release_game_confinement_now();
    }
}
void OverlayMenuInput::set_session_focused(bool focused) noexcept {
    auto& s=state();
    bool changed{},want_confine{},was_applied{},in_menu{};
    {std::scoped_lock lock(s.mutex);
        changed=s.session_focused!=focused;
        s.session_focused=focused;
        want_confine=s.confine_cursor;was_applied=s.confine_applied;
        in_menu=s.open||s.phase!=CapturePhase::idle;
    }
    if(!changed)return;
    if(!focused) {
        if(was_applied)release_game_confinement_now();
    } else if(want_confine&&!in_menu) {
        if(HWND fg=foreground_owned()){attach(fg);dispatch_confinement(fg);}
    }
}
void OverlayMenuInput::offset_pointer(float delta_x,float delta_y) noexcept {
    auto& s=state();std::scoped_lock lock(s.mutex);
    if(!s.open||s.phase!=CapturePhase::active||s.active_owner!=owner_)return;
    const float old_x=s.cursor.x,old_y=s.cursor.y;s.cursor.relative(delta_x,delta_y);
    const float applied_x=s.cursor.x-old_x,applied_y=s.cursor.y-old_y;
    for(auto& event:s.events)if(event.kind==OverlayMenuInputEventKind::mouse_position) {
        event.x=std::clamp(event.x+applied_x,0.F,float(s.cursor.width-1));
        event.y=std::clamp(event.y+applied_y,0.F,float(s.cursor.height-1));
    }
    position_locked(s);
}
OverlayMenuInputFrame OverlayMenuInput::poll(unsigned width,unsigned height) {
    discover_direct_input();auto& s=state();
    {bool deferred{};{std::scoped_lock lock(s.mutex);deferred=s.set_pos_deferred;}
        if(deferred){HMODULE user=GetModuleHandleW(L"user32.dll");if(user){std::scoped_lock install(s.install_mutex);try_hook_set_pos_locked(s,user);}}
    }
    HWND foreground=foreground_owned();bool lost{};
    {std::scoped_lock lock(s.mutex);lost=s.open&&s.target!=foreground;}
    if(lost)request_close();
    HWND control_window{};std::uint64_t revision{};CapturePhase phase{};std::uint64_t phase_tick{};unsigned phase_retries{};bool open_state{};
    {std::scoped_lock lock(s.mutex);control_window=s.capture.window;revision=s.revision;phase=s.phase;phase_tick=s.phase_tick;phase_retries=s.phase_retries;open_state=s.open;}
    if(control_window&&GetWindowThreadProcessId(control_window,nullptr)==GetCurrentThreadId()&&!window_dispatch_depth)service_capture(control_window,revision);
    if(foreground)attach(foreground);
    {
        bool want_game{},applied{},open_active{},session_focus{};
        HWND confined_win{};RECT expected_client{};std::uint64_t last_check{};
        {std::scoped_lock lock(s.mutex);
            open_active=s.open&&s.phase==CapturePhase::active&&s.target==foreground;
            session_focus=s.session_focused;
            want_game=!s.open&&s.phase==CapturePhase::idle&&s.confine_cursor&&s.session_focused;
            applied=s.confine_applied;confined_win=s.confine_window;
            expected_client=s.confine_client_rect;last_check=s.last_confine_check_tick;
        }
        if(applied&&(!foreground||!session_focus)) {
            release_game_confinement_now();
        } else if(applied&&(!want_game||confined_win!=foreground)) {
            if(confined_win&&IsWindow(confined_win)&&confined_win==foreground)dispatch_confinement(confined_win);
            else release_game_confinement_now();
            if(want_game&&foreground)dispatch_confinement(foreground);
        } else if(foreground&&(want_game||open_active)) {
            const auto now=GetTickCount64();
            bool need_refresh=(want_game&&!applied);
            if(!need_refresh&&now-last_check>=100) {
                {std::scoped_lock lock(s.mutex);s.last_confine_check_tick=now;}
                RECT actual{};
                Bypass bypass;
                if(!GetClipCursor(&actual)||expected_client.right<=expected_client.left||!rect_contained_in(actual,expected_client))
                    need_refresh=true;
            }
            if(need_refresh)dispatch_confinement(foreground);
        }
    }
    const bool pending_close=phase==CapturePhase::restoring||(!open_state&&phase==CapturePhase::active);
    if((phase==CapturePhase::acquiring||pending_close)&&GetTickCount64()-phase_tick>=250) {
        if(!control_window||!IsWindow(control_window)) {
            std::scoped_lock lock(s.mutex);
            if(s.revision==revision&&s.phase==phase) {
                s.capture={};s.phase=CapturePhase::idle;s.phase_retries=0;
                s.open=false;s.focused=false;s.active_owner=0;
                s.diag_flags|=kDiagPhaseTimeout;
            }
        } else if(pending_close||phase_retries<2) {
            // For acquiring, retry twice then reset (no Win32 state changed yet).
            // For restoring/pending_close, keep retrying while the HWND exists
            // so a temporary UI-thread loading hitch never skips capture cleanup.
            if(control_window==foreground)attach(control_window,true);
            {std::scoped_lock lock(s.mutex);if(s.revision==revision&&s.phase==phase){s.phase_tick=GetTickCount64();++s.phase_retries;}}
            PostMessageW(control_window,control_message,control_cookie,LPARAM(revision));
        } else {
            std::scoped_lock lock(s.mutex);
            if(s.revision==revision&&s.phase==phase) {
                s.capture={};s.phase=CapturePhase::idle;s.phase_retries=0;
                s.open=false;s.focused=false;s.active_owner=0;
                s.diag_flags|=kDiagPhaseTimeout;
            }
        }
    }
    const auto keys=autonomous::keybinds();
    const bool toggle_down=keybind_matches(keys.bindings[KeybindAction::open_interface],[](unsigned k){return (physical_key(int(k))&0x8000)!=0;}),escape=(physical_key(VK_ESCAPE)&0x8000)!=0;
    bool toggle{},closing{};
    {std::scoped_lock lock(s.mutex);
        toggle=foreground&&!keys.suspended&&toggle_down&&!s.toggle_latched;s.toggle_latched=toggle_down;
        if(toggle)s.diag_flags|=kDiagTogglePoll;
        closing=s.open&&escape&&!s.esc_latched;s.esc_latched=escape;
    }
    if(toggle){bool open{};{std::scoped_lock lock(s.mutex);open=s.open;}if(open)request_close();else request_open(owner_);}
    if(closing)request_close();
    std::array<bool,256> physical{};
    for(unsigned k=0;k<256;++k)physical[k]=(physical_key(int(k))&0x8000)!=0;
    const bool attached=foreground&&reinterpret_cast<WNDPROC>(GetWindowLongPtrW(foreground,GWLP_WNDPROC))==window_proc;
    OverlayMenuInputFrame frame;
    {std::scoped_lock lock(s.mutex);
        const float scale_x=float(std::max(1u,width))/s.cursor.width,scale_y=float(std::max(1u,height))/s.cursor.height;
        for(auto& event:s.events)if(event.kind==OverlayMenuInputEventKind::mouse_position){event.x*=scale_x;event.y*=scale_y;}
        s.cursor.resize(width,height);frame.open=s.open&&s.phase==CapturePhase::active&&s.active_owner==owner_;frame.focused=frame.open&&s.focused&&s.target==foreground;
        frame.requested_open=s.open&&s.active_owner==owner_;
        frame.transitioning=s.phase==CapturePhase::acquiring||s.phase==CapturePhase::restoring||(!s.open&&s.phase==CapturePhase::active);
        frame.mouse_valid=frame.focused;frame.mouse_x=s.cursor.x;frame.mouse_y=s.cursor.y;
        const auto chord=keys.bindings[KeybindAction::open_interface];
        frame.diagnostic_flags=(s.hook_mask&0x1FFFULL)|s.diag_flags|
            (foreground?kDiagForegroundOwned:0ULL)|(attached?kDiagWndProcAttached:0ULL)|
            (std::uint64_t(s.phase)<<28)|(s.open?(1ULL<<30):0ULL)|(keys.suspended?(1ULL<<31):0ULL);
        frame.diagnostic_detail=std::uint64_t(chord.key&0xFFFFu)|(std::uint64_t(chord.modifiers&0xFFFFu)<<16)|
            (std::uint64_t(s.reattach_count)<<32)|(std::uint64_t(s.last_win32_error)<<48);
        if(frame.open) {
            frame.keys=physical;
            for(unsigned b=0;b<5;++b)frame.mouse_down[b]=s.mouse.down[b];
            frame.events.swap(s.events);
            for(const auto& event:frame.events)if(event.kind==OverlayMenuInputEventKind::wheel){frame.wheel_x+=event.x;frame.wheel_y+=event.y;}
        } else {s.events.clear();}
    }
    return frame;
}
void apply_imgui_input(const OverlayMenuInputFrame& frame) {
    if(!ImGui::GetCurrentContext())return;
    auto& io=ImGui::GetIO();io.ConfigFlags|=ImGuiConfigFlags_NoMouseCursorChange;
    io.MouseDrawCursor=frame.open&&frame.mouse_valid;
    io.AddFocusEvent(frame.open&&frame.focused);
    for(const auto& event:frame.events) {
        switch(event.kind) {
        case OverlayMenuInputEventKind::mouse_position:io.AddMousePosEvent(event.x,event.y);break;
        case OverlayMenuInputEventKind::mouse_button:if(event.code<5)io.AddMouseButtonEvent(int(event.code),event.down);break;
        case OverlayMenuInputEventKind::wheel:io.AddMouseWheelEvent(event.x,event.y);break;
        case OverlayMenuInputEventKind::key:if(auto key=imgui_key(event.code);key!=ImGuiKey_None)io.AddKeyEvent(key,event.down);break;
        case OverlayMenuInputEventKind::text:io.AddInputCharacter(event.code);break;
        case OverlayMenuInputEventKind::focus:io.AddFocusEvent(event.down);break;
        }
    }
    io.AddMousePosEvent(frame.mouse_valid?frame.mouse_x:-FLT_MAX,frame.mouse_valid?frame.mouse_y:-FLT_MAX);
    for(unsigned b=0;b<5;++b)io.AddMouseButtonEvent(int(b),frame.open&&frame.mouse_down[b]);
    for(unsigned k=0;k<256;++k)if(auto key=imgui_key(k);key!=ImGuiKey_None)io.AddKeyEvent(key,frame.open&&frame.keys[k]);
    io.AddKeyEvent(ImGuiMod_Ctrl,frame.open&&(frame.keys[VK_CONTROL]||frame.keys[VK_LCONTROL]||frame.keys[VK_RCONTROL]));
    io.AddKeyEvent(ImGuiMod_Shift,frame.open&&(frame.keys[VK_SHIFT]||frame.keys[VK_LSHIFT]||frame.keys[VK_RSHIFT]));
    io.AddKeyEvent(ImGuiMod_Alt,frame.open&&(frame.keys[VK_MENU]||frame.keys[VK_LMENU]||frame.keys[VK_RMENU]));
    io.AddKeyEvent(ImGuiMod_Super,frame.open&&(frame.keys[VK_LWIN]||frame.keys[VK_RWIN]));
}
}
