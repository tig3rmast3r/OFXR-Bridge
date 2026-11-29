#pragma once

#include "xrfg/realvr_resolution.hpp"

#include <openxr/openxr.h>
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>

namespace xrfg::realvr_resolution {

class Observer {
public:
    Observer(const realvr_aspect::Title& title, const std::filesystem::path& exe, Report initial)
        : title_(title), report_(initial),
          log_(exe.parent_path() / L"RealVR64.log"),
          working_log_(std::filesystem::current_path() / L"RealVR64.log"),
          process_created_(process_creation_time()),
          worker_([this](std::stop_token stop) { collect(stop); }) {}

    void observe_views(const XrView* views, bool positions_valid) noexcept {
        if (!due(next_views_)) return;
        const std::array fov{bounds_of(views[0].fov), bounds_of(views[1].fov)};
        if (!fov[0].valid() || !fov[1].valid()) return;
        float ipd{};
        if (positions_valid) {
            const auto a = views[0].pose.position, b = views[1].pose.position;
            const auto distance = std::hypot(a.x - b.x, a.y - b.y, a.z - b.z);
            if (distance > .01F && distance < .15F) ipd = std::round(distance * 10000.F) / 10.F;
        }
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (!lock) return;
        report_.headset.fov = fov;
        if (ipd) report_.headset.ipd_mm = ipd;
    }

    void observe_frame(const XrFrameEndInfo* info) noexcept {
        if (!info || !info->layers || !due(next_frame_)) return;
        std::array<Size, 2> largest{};
        std::array<Bounds, 2> fov{};
        for (unsigned i = 0; i < info->layerCount; ++i) {
            const auto* layer = info->layers[i];
            if (!layer || layer->type != XR_TYPE_COMPOSITION_LAYER_PROJECTION) continue;
            const auto& projection = *reinterpret_cast<const XrCompositionLayerProjection*>(layer);
            if (projection.viewCount != 2 || !projection.views) continue;
            std::array<Size, 2> eyes{};
            for (unsigned eye = 0; eye < 2; ++eye) {
                const auto extent = projection.views[eye].subImage.imageRect.extent;
                eyes[eye] = {static_cast<unsigned>(extent.width), static_cast<unsigned>(extent.height)};
            }
            if (!eyes[0].valid() || !eyes[1].valid() ||
                eyes[0].pixels() + eyes[1].pixels() <= largest[0].pixels() + largest[1].pixels()) continue;
            largest = eyes;
            fov = {bounds_of(projection.views[0].fov), bounds_of(projection.views[1].fov)};
        }
        if (!largest[0].valid()) return;
        std::unique_lock lock(mutex_, std::try_to_lock);
        if (!lock) return;
        report_.submitted = largest;
        report_.submitted_fov = fov;
    }

private:
    static bool due(std::atomic<ULONGLONG>& next) noexcept {
        const auto now = GetTickCount64();
        auto time = next.load(std::memory_order_relaxed);
        return now >= time && next.compare_exchange_strong(time, now + 150, std::memory_order_relaxed);
    }

    static Bounds bounds_of(XrFovf fov) noexcept {
        if (std::abs(fov.angleLeft) >= 1.55F || std::abs(fov.angleRight) >= 1.55F ||
            std::abs(fov.angleDown) >= 1.55F || std::abs(fov.angleUp) >= 1.55F) return {};
        const auto tangent = [](float angle) { return std::round(std::tan(angle) * 10000.F) / 10000.F; };
        const Bounds result{tangent(fov.angleLeft), tangent(fov.angleRight), tangent(fov.angleDown), tangent(fov.angleUp)};
        return result.valid() ? result : Bounds{};
    }

    static std::uint64_t file_time(FILETIME time) noexcept {
        return (std::uint64_t{time.dwHighDateTime} << 32) | time.dwLowDateTime;
    }

    static std::uint64_t process_creation_time() noexcept {
        FILETIME created{}, exited{}, kernel{}, user{};
        GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user);
        return file_time(created);
    }

    bool poll_log(const std::filesystem::path& path, LogGeometry& geometry) {
        struct File {
            HANDLE value;
            ~File() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
        } file{CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
        BY_HANDLE_FILE_INFORMATION info{};
        if (file.value == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(file.value, &info) ||
            file_time(info.ftLastWriteTime) < process_created_) return false;
        const auto size = (std::uint64_t{info.nFileSizeHigh} << 32) | info.nFileSizeLow;
        const auto index = (std::uint64_t{info.nFileIndexHigh} << 32) | info.nFileIndexLow;
        const auto written = file_time(info.ftLastWriteTime);
        if (size == log_size_ && index == log_index_ && written == log_modified_ && path == active_log_) return true;
        const auto count = static_cast<DWORD>(std::min<std::uint64_t>(size, 128 * 1024));
        LARGE_INTEGER offset{};
        offset.QuadPart = size - count;
        std::string bytes(count, '\0');
        DWORD read{};
        if (!SetFilePointerEx(file.value, offset, nullptr, FILE_BEGIN) ||
            !ReadFile(file.value, bytes.data(), count, &read, nullptr)) return false;
        bytes.resize(read);
        const auto parsed = read_log_geometry(bytes);
        if (index != log_index_ || size < log_size_ || path != active_log_) geometry = {};
        if (parsed.source.valid()) geometry = parsed;
        else if (parsed.fov[0].valid() && parsed.fov[1].valid()) geometry.fov = parsed.fov;
        if (parsed.reported_fov[0].valid() && parsed.reported_fov[1].valid())
            geometry.reported_fov = parsed.reported_fov;
        log_size_ = size;
        log_index_ = index;
        log_modified_ = written;
        active_log_ = path;
        return true;
    }

    void collect(std::stop_token stop) noexcept {
        try {
            Report saved;
            LogGeometry geometry;
            std::mutex timer;
            std::unique_lock lock(timer);
            for (;;) {
                if (!poll_log(log_, geometry) && working_log_ != log_) poll_log(working_log_, geometry);
                Report current;
                {
                    std::scoped_lock sample(mutex_);
                    current = report_;
                }
                current.source = geometry.source;
                current.luke_fov = geometry.fov;
                if (!current.headset.fov[0].valid() && geometry.reported_fov[0].valid() &&
                    geometry.reported_fov[1].valid()) current.headset.fov = geometry.reported_fov;
                if (current != saved && save(title_, current)) saved = current;
                if (stop.stop_requested()) break;
                wake_.wait_for(lock, stop, std::chrono::milliseconds(250), [] { return false; });
            }
        } catch (...) {}
    }

    const realvr_aspect::Title& title_;
    std::mutex mutex_;
    Report report_;
    std::filesystem::path log_, working_log_, active_log_;
    std::uint64_t process_created_{}, log_size_{}, log_index_{}, log_modified_{};
    std::atomic<ULONGLONG> next_views_{}, next_frame_{};
    std::condition_variable_any wake_;
    std::jthread worker_;
};

} // namespace xrfg::realvr_resolution
