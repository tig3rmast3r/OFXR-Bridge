#pragma once

#include <cstdint>
#include <windows.h>
#include <dxgi.h>

namespace xrfg::detail {

// The bridge serializes waits on this auto-reset event. A timed-out
// registration can still wake the caller waiting for a later slot.
template<class Fence>
[[nodiscard]] HRESULT wait_for_copy_fence(Fence* fence, std::uint64_t value,
    HANDLE event, DWORD timeout_ms = 2000) noexcept {
    if (!value) return S_OK;
    if (!fence) return E_POINTER;
    const auto status = [&]() noexcept -> HRESULT {
        const auto completed = fence->GetCompletedValue();
        if (completed == UINT64_MAX) return DXGI_ERROR_DEVICE_REMOVED;
        return completed >= value ? S_OK : S_FALSE;
    };
    auto ready = status();
    if (ready != S_FALSE) return ready;

    // A null event makes SetEventOnCompletion block without a timeout.
    if (!event || event == INVALID_HANDLE_VALUE) return HRESULT_FROM_WIN32(ERROR_INVALID_HANDLE);
    const auto start = GetTickCount64();
    const HRESULT result = fence->SetEventOnCompletion(value, event);
    if (FAILED(result)) return result;
    // An earlier wake leaves this registration armed. Keep its original deadline.
    for (;;) {
        const auto elapsed = GetTickCount64() - start;
        const auto remaining = elapsed < timeout_ms
            ? timeout_ms - static_cast<DWORD>(elapsed) : 0;
        const DWORD waited = WaitForSingleObject(event, remaining);
        if (waited == WAIT_FAILED) {
            const auto error = GetLastError();
            return HRESULT_FROM_WIN32(error == ERROR_SUCCESS ? ERROR_GEN_FAILURE : error);
        }
        ready = status();
        if (ready != S_FALSE) return ready;
        if (waited != WAIT_OBJECT_0 || !remaining) {
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        }
    }
}

} // namespace xrfg::detail
