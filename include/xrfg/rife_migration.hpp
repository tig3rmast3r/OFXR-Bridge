#pragma once
#include <windows.h>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <string>
#include <vector>
#include <stdexcept>

namespace xrfg::rife_migration {
namespace fs = std::filesystem;
struct Targets {
    bool runtime{};
    std::vector<fs::path> cache;
    bool empty() const { return !runtime && cache.empty(); }
};
inline bool plain(const fs::path& path) {
    auto attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_REPARSE_POINT);
}
inline bool engine_file(const std::wstring& name) {
    const bool lock = name.starts_with(L"builder-");
    const auto offset = lock ? 8u : 0u;
    if (name.size() <= offset + 64) return false;
    auto suffix = name.substr(offset + 64);
    if (lock ? suffix != L".lock" :
        suffix != L".engine" && suffix != L".json" && suffix != L".request.json" &&
        suffix != L".result.json" && suffix != L".build.log") return false;
    return name.find_first_not_of(L"0123456789abcdef", offset) == offset + 64;
}
inline Targets inspect(const fs::path& base) {
    Targets result;
    if (!base.is_absolute() || base.filename() != L"ofxr-bridge" || !plain(base)) return result;
    const auto root = base/L"RIFE/runtime";
    if (plain(root.parent_path()) && plain(root) && plain(root/L"install-receipt.json") &&
        !fs::exists(root/L"vulkan") && fs::is_regular_file(root/L"python/python.exe") &&
        fs::is_regular_file(root/L"app/worker.py")) {
        std::ifstream file(root/L"install-receipt.json");
        std::string text((std::istreambuf_iterator<char>(file)), {});
        std::erase_if(text, [](char c){ return c==' ' || c=='\n' || c=='\r' || c=='\t'; });
        result.runtime = text.find("\"backend\":\"nvidia\"") != std::string::npos;
    }
    const auto cache = base/L"RIFECache";
    if (plain(cache) && fs::is_directory(cache))
        for (auto& item : fs::directory_iterator(cache))
            if (plain(item.path()) && item.is_regular_file() && engine_file(item.path().filename().wstring()))
                result.cache.push_back(item.path());
    std::sort(result.cache.begin(), result.cache.end());
    return result;
}
struct Lease {
    HANDLE handle;
    ~Lease() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
};
inline void remove_confirmed(const fs::path& base, const Targets& offered) {
    if (offered.empty()) return;
    if (!base.is_absolute() || base.filename()!=L"ofxr-bridge" || !plain(base)) throw std::runtime_error("Unsafe path");
    const auto dir = base/L"RIFE";
    if (!fs::exists(dir)) fs::create_directory(dir);
    if (!plain(dir)) throw std::runtime_error("Unsafe RIFE path");
    Lease lease{CreateFileW((dir/L".runtime.lease").c_str(), GENERIC_READ|GENERIC_WRITE, 0,
        nullptr, OPEN_ALWAYS, FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
    if (lease.handle==INVALID_HANDLE_VALUE || fs::exists(dir/L".runtime.transaction.json") ||
        fs::exists(dir/L"runtime/.ofxr-overlay.transaction.json")) throw std::runtime_error("Runtime busy");
    const auto targets = inspect(base);
    if (offered.runtime != targets.runtime || offered.cache != targets.cache)
        throw std::runtime_error("RIFE changed during confirmation");
    if (targets.runtime)
        for (auto& item : fs::recursive_directory_iterator(dir/L"runtime"))
            if (!plain(item.path())) throw std::runtime_error("Unsafe runtime entry");
    for (auto& path : targets.cache) {
        Lease check{CreateFileW(path.c_str(), DELETE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr)};
        if (check.handle==INVALID_HANDLE_VALUE) throw std::runtime_error("Cache busy");
    }
    for (auto& path : targets.cache) fs::remove(path);
    if (targets.runtime) fs::remove_all(dir/L"runtime");
}
} // namespace xrfg::rife_migration
