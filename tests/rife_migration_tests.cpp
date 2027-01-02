#include "xrfg/rife_migration.hpp"
#include "xrfg/rife_runtime_lease.hpp"
#include <iostream>

namespace fs = std::filesystem;
namespace migration = xrfg::rife_migration;

void check(bool value) {
    if (!value) throw std::runtime_error("Unexpected cleanup decision");
}

int main() {
    auto temp = fs::temp_directory_path() / (L"ofxr-migration-" + std::to_wstring(GetCurrentProcessId()));
    if (!fs::create_directory(temp)) return 1;
    try {
        const auto base = temp/L"ofxr-bridge";
        const auto runtime = base/L"RIFE/runtime";
        const auto cache = base/L"RIFECache";
        const auto engine = cache/(std::wstring(64,L'a')+L".engine");
        fs::create_directories(runtime/L"python");
        fs::create_directories(runtime/L"app");
        fs::create_directories(cache);
        std::ofstream(runtime/L"python/python.exe") << "test";
        std::ofstream(runtime/L"app/worker.py") << "test";
        std::ofstream(runtime/L"install-receipt.json") << R"({"backend": "vulkan"})";
        std::ofstream(cache/L"keep.engine") << "unrelated";
        check(migration::inspect(base).empty());
        std::ofstream(runtime/L"install-receipt.json") << R"({"backend": "nvidia"})";
        std::ofstream(engine) << "test";
        fs::create_directory(runtime/L"vulkan");
        check(!migration::inspect(base).runtime);
        fs::remove(runtime/L"vulkan");
        auto offered = migration::inspect(base);
        check(offered.runtime && offered.cache.size()==1);
        migration::remove_confirmed(base,{});
        check(fs::exists(engine) && fs::exists(runtime));
        {
            xrfg::RifeRuntimeReadLease reader;
            check(reader.acquire(runtime));
            bool busy = false;
            try { migration::remove_confirmed(base,offered); }
            catch (const std::runtime_error&) { busy = true; }
            check(busy && fs::exists(engine) && fs::exists(runtime));
        }
        migration::remove_confirmed(base,offered);
        check(!fs::exists(runtime) && !fs::exists(engine) && fs::exists(cache/L"keep.engine"));
        check(migration::inspect(base).empty());
        fs::remove_all(temp);
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << std::endl;
        return 1;
    }
}
