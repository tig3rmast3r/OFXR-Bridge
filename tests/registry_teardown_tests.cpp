// Regression for the DI2 + UEVR exit crash (v1252): UEVR exits without
// xrDestroySession, so the layer's static teardown destroys the sessions.
// A session destructor looks itself up again (overlay swapchain destroy ->
// private_chain_owner). This program reproduces that at real process exit:
// namespace-scope registry + marker, two sessions, return from main.
// Without the marker the lookup copies the dying entry (destructor recursion)
// or walks freed nodes; ctest also requires the "clean" line printed by the
// last destructor.
#include "xrfg/registry_teardown.hpp"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace {

struct Session;
std::mutex g_mutex;
std::unordered_map<int, std::shared_ptr<Session>> g_registry;
constinit std::atomic_bool g_torn_down{false};
xrfg::RegistryTeardownMarker g_marker{g_torn_down};

int g_destroyed = 0;
int g_found_during_teardown = 0;
constexpr int kSessions = 2;

std::shared_ptr<Session> owner_of(int key) {
    if (!xrfg::registries_live(g_torn_down)) return {};
    std::scoped_lock lock(g_mutex);
    const auto it = g_registry.find(key);
    return it == g_registry.end() ? nullptr : it->second;
}

struct Session {
    int key{};
    explicit Session(int k) : key(k) {}
    ~Session() {
        if (++g_destroyed > kSessions) {
            std::fprintf(stderr, "FAIL: destructor re-entered (resurrected registry entry)\n");
            std::fflush(stderr);
            std::_Exit(2);
        }
        if (owner_of(key)) ++g_found_during_teardown;
        if (g_destroyed == kSessions) {
            if (g_found_during_teardown == 0)
                std::puts("registry_teardown_tests: static teardown clean");
            else
                std::puts("FAIL: dying entry handed out during teardown");
            std::fflush(stdout);
        }
    }
};

} // namespace

int main() {
    for (int key = 1; key <= kSessions; ++key) g_registry.emplace(key, std::make_shared<Session>(key));
    // While the process runs, lookups behave normally.
    const auto live = owner_of(1);
    if (!live || live->key != 1 || live.use_count() != 2) {
        std::puts("FAIL: live lookup");
        return 1;
    }
    std::puts("registry_teardown_tests: live lookup ok");
    return 0; // sessions are destroyed by g_registry's static destructor
}
