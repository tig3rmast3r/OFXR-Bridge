#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace xrfg {

struct Vec3 {
    float x{};
    float y{};
    float z{};
};

struct Quaternion {
    float x{};
    float y{};
    float z{};
    float w{1.0F};
};

struct Pose {
    Quaternion orientation{};
    Vec3 position{};
};

struct TimedPose {
    std::int64_t time_ns{};
    Pose pose{};
};

[[nodiscard]] Quaternion normalize(Quaternion value) noexcept;
[[nodiscard]] Quaternion slerp_shortest(Quaternion from, Quaternion to, float alpha) noexcept;
[[nodiscard]] Pose interpolate_pose(const Pose& from, const Pose& to, float alpha) noexcept;
// The pose `fraction` of the way along the motion from `from` to `to`: the
// rotation between them turned through `fraction` of its angle about its own
// axis, and the translation scaled alike. 0 is `from` and 1 is `to`; between
// them it is interpolate_pose, and past 1 the motion carries on at the same
// rate, for a frame shown after `to`. Negative fractions are taken as 0.
[[nodiscard]] Pose pose_at_fraction(const Pose& from, const Pose& to, float fraction) noexcept;
// The angle in radians between two orientations, 0 to pi.
[[nodiscard]] float rotation_angle(Quaternion from, Quaternion to) noexcept;
[[nodiscard]] std::optional<TimedPose> midpoint(const TimedPose& previous, const TimedPose& current) noexcept;

// OpenXR XrVersion encoding for StrandXR 0.6.101 (build 28), which snapped
// submitted projection view poses back to PoseHistory and caused timewarp shake.
// Any StrandXR build reporting a different runtimeVersion reconstructs the head
// pose directly from the submitted views and supports synthetic pose interpolation.
inline constexpr std::uint64_t kStrandXrPoseSnapVersion =
    (0ULL << 48) | (6ULL << 32) | 101ULL;

[[nodiscard]] inline bool synthetic_pose_interpolation_denylisted_runtime(
    std::string_view runtime_name,
    std::uint64_t runtime_version) noexcept {
    constexpr std::string_view kStrandXr = "strandxr";
    if (runtime_version != kStrandXrPoseSnapVersion || runtime_name.size() < kStrandXr.size()) {
        return false;
    }
    const auto lower = [](char c) noexcept -> unsigned char {
        const auto uc = static_cast<unsigned char>(c);
        return (uc >= 'A' && uc <= 'Z') ? static_cast<unsigned char>(uc - 'A' + 'a') : uc;
    };
    for (std::size_t i = 0; i + kStrandXr.size() <= runtime_name.size(); ++i) {
        bool match = true;
        for (std::size_t j = 0; j < kStrandXr.size(); ++j) {
            if (lower(runtime_name[i + j]) != static_cast<unsigned char>(kStrandXr[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

}  // namespace xrfg
