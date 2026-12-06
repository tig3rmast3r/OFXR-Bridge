#pragma once
#include <atomic>

namespace xrfg {
// Process-exit guard for namespace-scope registries (maps of shared_ptr).
// Define the flag constinit and the marker AFTER the registries it protects:
// static objects are destroyed in reverse order of construction, so the
// marker's destructor runs before any registry starts destroying elements.
//
// Why: UEVR exits without xrDestroySession, so g_sessions' static teardown
// destroys the session, and its overlay destroys its swapchain through a
// lookup that walks g_sessions. Walking a map whose nodes are being freed
// either copies the dying shared_ptr (count 0 -> 1 -> 0, the destructor runs
// again until the stack overflows: DI2 + UEVR, v1252) or reads freed nodes.
// Lookups must see "torn down" and touch no registry instead.
class RegistryTeardownMarker {
public:
    explicit constexpr RegistryTeardownMarker(std::atomic_bool& torn_down) noexcept : torn_down_(torn_down) {}
    ~RegistryTeardownMarker() { torn_down_.store(true, std::memory_order_release); }
    RegistryTeardownMarker(const RegistryTeardownMarker&) = delete;
    RegistryTeardownMarker& operator=(const RegistryTeardownMarker&) = delete;

private:
    std::atomic_bool& torn_down_;
};

[[nodiscard]] inline bool registries_live(const std::atomic_bool& torn_down) noexcept {
    return !torn_down.load(std::memory_order_acquire);
}
} // namespace xrfg
