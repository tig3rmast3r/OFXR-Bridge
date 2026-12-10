#pragma once
#include <windows.h>
#include <nvsdk_ngx_defs.h>
#include <string>
#include <utility>
#include <vector>

namespace xrfg {
inline std::wstring ngx_module_directory(HMODULE module) {
    std::wstring path(32768,L'\0');
    const auto size=GetModuleFileNameW(module,path.data(),static_cast<DWORD>(path.size()));
    if(!size||size>=path.size())return {};
    path.resize(size);
    const auto separator=path.find_last_of(L"\\/");
    return separator==std::wstring::npos?std::wstring{}:path.substr(0,separator);
}

inline std::wstring ngx_application_directory() {
    return ngx_module_directory(nullptr);
}

inline std::wstring ngx_address_module_directory(const void* address,HMODULE exclude=nullptr) {
    if(!address)return {};
    HMODULE module{};
    if(!GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(address),&module)||!module||module==exclude)
        return {};
    return ngx_module_directory(module);
}

inline std::vector<std::wstring> ngx_loaded_feature_directories() {
    std::vector<std::wstring> directories;
    for(const auto* name:{L"nvngx_dlss.dll",L"nvngx_dlssd.dll",L"nvngx_dlssg.dll"}) {
        const auto module=GetModuleHandleW(name);
        if(!module)continue;
        auto dir=ngx_module_directory(module);
        if(!dir.empty())directories.push_back(std::move(dir));
    }
    return directories;
}

// NGX keeps the first initialization's search list for the process. Private
// OFXR initialization must include the game's models even before game NGX
// startup, plus any plugin directory holding an already-loaded NGX feature DLL
// or calling DLL. Keep an existing caller's paths and logging/callback policy
// intact, and keep OFXR's layer directory last so game/plugin models win.
class NgxFeaturePaths {
    NVSDK_NGX_FeatureCommonInfo info_{};
    std::wstring application_,layer_;
    std::vector<std::wstring> extra_;
    std::vector<const wchar_t*> paths_;
    bool changed_{};
    void append(const std::wstring& path) {
        if(path.empty())return;
        for(const auto* existing:paths_)
            if(existing&&!_wcsicmp(existing,path.c_str()))return;
        paths_.push_back(path.c_str());changed_=true;
    }
public:
    explicit NgxFeaturePaths(const NVSDK_NGX_FeatureCommonInfo* caller,
        std::wstring layer,std::wstring application=ngx_application_directory(),
        std::vector<std::wstring> extra=ngx_loaded_feature_directories())
        :application_(std::move(application)),layer_(std::move(layer)),extra_(std::move(extra)) {
        if(caller)info_=*caller;
        if(caller&&caller->PathListInfo.Path)
            paths_.assign(caller->PathListInfo.Path,
                caller->PathListInfo.Path+caller->PathListInfo.Length);
        append(application_);
        for(const auto& path:extra_) {
            if(!layer_.empty()&&!_wcsicmp(path.c_str(),layer_.c_str()))continue;
            append(path);
        }
        append(layer_);
        info_.PathListInfo.Path=paths_.empty()?nullptr:paths_.data();
        info_.PathListInfo.Length=static_cast<unsigned int>(paths_.size());
    }
    NgxFeaturePaths(const NgxFeaturePaths&)=delete;
    NgxFeaturePaths& operator=(const NgxFeaturePaths&)=delete;
    const NVSDK_NGX_FeatureCommonInfo* get() const noexcept {return &info_;}
    bool changed() const noexcept {return changed_;}
};
}
