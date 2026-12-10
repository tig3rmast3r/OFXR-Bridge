#pragma once

#include "xrfg/realvr_aspect_scope.hpp"

#include <cstdint>
#include <optional>
#include <string_view>

namespace xrfg::realvr_resolution {

struct Size {
    std::uint32_t width{}, height{};
    [[nodiscard]] bool valid() const noexcept;
    [[nodiscard]] std::uint64_t pixels() const noexcept { return std::uint64_t{width} * height; }
    bool operator==(const Size&) const = default;
};

// Signed ray tangents in each eye's own projection, with positive Y up.
struct Bounds {
    float left{}, right{}, down{}, up{};
    [[nodiscard]] bool valid() const noexcept;
    bool operator==(const Bounds&) const = default;
};

struct Headset {
    std::uint64_t id{};
    std::array<Size, 2> recommended;
    std::array<Bounds, 2> fov;
    float ipd_mm{};
    bool operator==(const Headset&) const = default;
};

enum class Setup : unsigned { off, applied, needs_measurement, failed };

struct Report {
    std::uint64_t launch{}; // system FILETIME of the OpenXR session
    std::uint64_t version{}; // four 16-bit file version components
    bool supported{};
    Setup setup{};
    Size applied_size;
    Headset headset;
    Size source;
    std::array<Size, 2> submitted;
    std::array<Bounds, 2> submitted_fov;
    std::array<Bounds, 2> luke_fov; // R.E.A.L. "Using ... eye FOV" after HFOV/VFOV
    bool operator==(const Report&) const = default;
};

struct Comparison {
    std::array<Size, 2> visible;
    double wasted_percent{};
    Size equivalent;
    std::array<Size, 2> fixed_visible;
    double fixed_wasted_percent{};
    bool adjusted_fov{};
};

struct LogGeometry {
    Size source;
    std::array<Bounds, 2> fov;
    std::array<Bounds, 2> reported_fov;
};

[[nodiscard]] std::optional<Comparison> compare(const Report&) noexcept;
[[nodiscard]] bool same_headset(const Headset&, const Headset&) noexcept;
[[nodiscard]] bool can_enable(const realvr_aspect::Title&, const Report&) noexcept;
[[nodiscard]] LogGeometry read_log_geometry(std::string_view text) noexcept;

[[nodiscard]] Report load(const realvr_aspect::Title&) noexcept;
[[nodiscard]] Headset latest_headset() noexcept;
bool save(const realvr_aspect::Title&, const Report&) noexcept;

} // namespace xrfg::realvr_resolution
