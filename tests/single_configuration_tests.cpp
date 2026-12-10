#include "xrfg/autonomous_control.hpp"
#include "xrfg/dlssg_profile.hpp"
#include <windows.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

int main() {
    using namespace xrfg::autonomous;
    const auto root=std::filesystem::temp_directory_path()/(L"ofxr-single-config-"+std::to_wstring(GetCurrentProcessId()));
    if(configuration_path().parent_path().filename()!=L"ofxr-bridge") {
        std::cerr<<"Stable shared data root must be ofxr-bridge\n";return 1;
    }
    SetEnvironmentVariableW(L"OFXR_BRIDGE_PROFILE_DIR",root.c_str());
    const auto check=[](bool ok,const char* why){if(!ok)throw std::runtime_error(why);};
    try {
        std::filesystem::create_directories(root);
        std::ofstream(root/L"autonomous.ini")<<"[ofxr]\nbackend=1\ndiagnostics=1\nnr_intensity=0.7\n";
        std::ofstream(root/L"tray.ini")<<"[tray]\npause_hotkey=ctrl+alt+f7\nsteamvr_separate_queue=0\n";
        check(initialize_user_configuration(),"fresh configuration creation failed");
        check(configuration_path().filename()==L"ofxr-bridge.ini","single public INI name");
        auto state=snapshot();
        check(state.desired==sanitize(Settings{}),"fresh defaults must ignore old autonomous/tray files entirely");
        check(!benchmark_enabled(),"Basic mode keeps benchmarks disabled");
        auto adv=state.desired;adv.advanced_mode=true;
        check(request(adv) && benchmark_enabled(),"AdvancedMode enables benchmarks without a separate tray toggle");
        auto changed=state.desired;changed.advanced_mode=false;changed.overlay_position=0;
        check(request(changed) && !benchmark_enabled(),"returning to Basic disables benchmarks");
        wchar_t hotkey[128]{};GetPrivateProfileStringW(L"tray",L"pause_hotkey",L"",hotkey,128,configuration_path().c_str());
        check(std::wstring(hotkey).empty(),"old tray preferences must not be imported");
        check(write_configuration_sections(configuration_path(),"[tray]\npause_hotkey=ctrl+alt+f7\n"),"new tray preferences");
        check(request(state.desired),"save runtime preferences alongside new tray preferences");
        GetPrivateProfileStringW(L"tray",L"pause_hotkey",L"",hotkey,128,configuration_path().c_str());
        check(std::wstring(hotkey)==L"ctrl+alt+f7","new settings sections must coexist");
        check(xrfg::standalone::remember_dlssg_game(configuration_path(),xrfg::standalone::process_executable()),"remember game in shared INI");
        using namespace xrfg::standalone;
        check(preferred_dlssg_preset(configuration_path())==DlssgPreset::a,"A is the initial preference without importing old settings");
        check(remember_dlssg_preset(configuration_path(),DlssgPreset::c),"explicit C choice remains available");
        check(request(state.desired) && xrfg::standalone::last_dlssg_game(configuration_path())==xrfg::standalone::process_executable(),
            "later UI save must preserve offline preset target");
        check(preferred_dlssg_preset(configuration_path())==DlssgPreset::c,"renderer save preserves explicit C");
        check(remember_dlssg_game(configuration_path(),process_executable()) && preferred_dlssg_preset(configuration_path())==DlssgPreset::c,"game discovery does not reset explicit preference");
        check(remember_dlssg_preset(configuration_path(),DlssgPreset::game_default) && preferred_dlssg_preset(configuration_path())==DlssgPreset::game_default,"explicit game default can opt out");
        check(remember_dlssg_preset(configuration_path(),DlssgPreset::a) && last_dlssg_game(configuration_path())==process_executable(),"select A without losing the remembered game");
        check(write_configuration_sections(configuration_path(),"[tray]\npause_hotkey=off\nsteamvr_separate_queue=1\n"),"tray save");
        check(parse_settings([&]{std::ifstream in(configuration_path());return std::string(std::istreambuf_iterator<char>(in),{});}()).backend==Settings{}.backend,
            "tray save must preserve rendering choices");
        const auto read_raw=[](const std::filesystem::path& p){
            std::ifstream in(p,std::ios::binary);return std::string(std::istreambuf_iterator<char>(in),{});
        };
        // Repeated saves must not accumulate blank lines or leave leading blank lines or CRLF.
        for(int i=0;i<6;++i) {
            check(request(state.desired),"repeated request save");
            check(write_configuration_sections(configuration_path(),"[tray]\r\npause_hotkey=off\r\nsteamvr_separate_queue=1\r\n"),"repeated tray save");
        }
        const auto steady=read_raw(configuration_path());
        check(!steady.empty() && steady.front()!='\n' && steady.front()!='\r',"no leading blank line in INI");
        check(steady.find('\r')==std::string::npos,"normalized LF line endings in INI");
        check(steady.find("\n\n\n")==std::string::npos,"no repeated blank lines after saves");
        check(request(state.desired),"idempotent settings save");
        const auto after_second_settings=read_raw(configuration_path());
        check(request(state.desired) && read_raw(configuration_path())==after_second_settings,"consecutive settings saves are byte-identical");
        // Existing bloated legacy INI files self-heal on the next merge.
        {
            std::ofstream bloated(configuration_path(),std::ios::binary|std::ios::trunc);
            bloated<<"\r\n\r\n[Tray]\r\npause_hotkey=f7\r\n\r\n\r\n\r\n[ofxr]\nbackend=0\n\n\n\n[dlssg]\npreset=3\n\n\n";
        }
        check(write_configuration_sections(configuration_path(),"[tray]\r\npause_hotkey=off\r\n"),"self-heal bloated INI");
        const auto healed=read_raw(configuration_path());
        check(!healed.empty() && healed.front()=='[',"healed starts with section");
        check(healed.find("\n\n\n")==std::string::npos && healed.find('\r')==std::string::npos,"bloated blank lines and CRLF removed");
        check(healed.find("[Tray]")==std::string::npos && healed.find("[tray]")!=std::string::npos,"case-insensitive section replacement");
        check(set_configuration_key(configuration_path(),"tray","desktop_font_scale","125"),"set desktop_font_scale key");
        check(GetPrivateProfileIntW(L"tray",L"desktop_font_scale",100,configuration_path().c_str())==125,"desktop_font_scale saved in [tray]");
        check(set_configuration_key(configuration_path(),"tray","desktop_font_scale","110"),"update desktop_font_scale key");
        check(GetPrivateProfileIntW(L"tray",L"desktop_font_scale",100,configuration_path().c_str())==110,"desktop_font_scale updated in place");
        check(read_raw(configuration_path()).find("\n\n\n")==std::string::npos,"set_configuration_key keeps clean spacing");
        check(std::filesystem::exists(root/L"autonomous.ini") && std::filesystem::exists(root/L"tray.ini"),"legacy rollback inputs are retained");
        for(const auto* name:{L"ofxr-bridge.ini",L"autonomous.ini",L"tray.ini"})std::filesystem::remove(root/name);
        std::filesystem::remove(root);
        std::cout<<"Fresh single INI, no legacy import, shared sections, offline target and benchmark flag PASS\n";
        return 0;
    } catch(const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}
