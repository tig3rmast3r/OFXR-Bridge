#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>
#include <optional>

namespace xrfg {
// OSR for stock UEVR's Alternating/AFR rendering method. UEVR renders one eye
// per game frame and ends one OpenXR frame per pair of game frames. OFXR
// splits each pair: when the first eye is released it reconstructs the other
// eye from it and ends an extra frame, and when the second eye is released it
// reconstructs the first eye from it before UEVR's own xrEndFrame. Every game
// frame then reaches the headset with one real and one reconstructed eye, as
// with Luke Ross's alternate-eye rendering. The GPU passes are Full OSR's
// (src/d3d12/osr_full_warp.hlsl); these are the CPU-side rules.
//
// Conventions: UE view space (x right, y up, z forward), row vectors
// (v' = v * M), reversed infinite depth (depth = near / z), as UE renders.

using UevrMatrix = std::array<float, 16>;

// UEVR's VR_RenderingMethod value for Alternating/AFR.
constexpr int kUevrRenderingMethodAlternating = 2;
// UEVR's VR_SynchronizationMode values: Early (0), Late (1), Very Late (2, default).
constexpr int kUevrSynchronizationEarly = 0;
constexpr int kUevrSynchronizationLate = 1;
constexpr int kUevrSynchronizationVeryLate = 2;

inline UevrMatrix uevr_identity() noexcept {
    return {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
}

inline UevrMatrix uevr_multiply(const UevrMatrix& a, const UevrMatrix& b) noexcept {
    UevrMatrix r{};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) {
            float s = 0;
            for (int k = 0; k < 4; ++k) s += a[i * 4 + k] * b[k * 4 + j];
            r[i * 4 + j] = s;
        }
    return r;
}

// Rigid transform inverse (rotation rows 0-2, translation row 3).
inline UevrMatrix uevr_rigid_inverse(const UevrMatrix& m) noexcept {
    UevrMatrix r{};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) r[i * 4 + j] = m[j * 4 + i];
    for (int j = 0; j < 3; ++j)
        r[12 + j] = -(m[12] * r[0 * 4 + j] + m[13] * r[1 * 4 + j] + m[14] * r[2 * 4 + j]);
    r[15] = 1;
    return r;
}

// General 4x4 inverse; false when singular.
inline bool uevr_invert(const UevrMatrix& m, UevrMatrix& out) noexcept {
    double a[4][8]{};
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 4; ++j) a[i][j] = m[i * 4 + j];
        a[i][4 + i] = 1;
    }
    for (int c = 0; c < 4; ++c) {
        int pivot = c;
        for (int r = c + 1; r < 4; ++r) if (std::abs(a[r][c]) > std::abs(a[pivot][c])) pivot = r;
        if (std::abs(a[pivot][c]) < 1e-12) return false;
        if (pivot != c) for (int j = 0; j < 8; ++j) std::swap(a[c][j], a[pivot][j]);
        const double inv = 1.0 / a[c][c];
        for (int j = 0; j < 8; ++j) a[c][j] *= inv;
        for (int r = 0; r < 4; ++r) {
            if (r == c) continue;
            const double f = a[r][c];
            if (f != 0) for (int j = 0; j < 8; ++j) a[r][j] -= f * a[c][j];
        }
    }
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j) out[i * 4 + j] = static_cast<float>(a[i][4 + j]);
    return true;
}

// Yaw of an OpenXR orientation (x, y, z, w; y up), degrees.
inline float uevr_xr_yaw_degrees(const std::array<float, 4>& q) noexcept {
    return std::atan2(2.0F * (q[3] * q[1] + q[0] * q[2]), 1.0F - 2.0F * (q[1] * q[1] + q[2] * q[2])) * 57.29578F;
}
inline double uevr_wrap_degrees(double a) noexcept { while (a > 180) a -= 360; while (a < -180) a += 360; return a; }

// The share of the engine camera's yaw step over a pair that a stick turned,
// degrees of UE yaw. The engine camera can also carry the head's own turn:
// in Atomic Heart (aim from a controller, the pawn's control rotation) the
// yaw UEVR adds stays put while the engine yaw follows the head, so 99% of
// its steps were the head's (r39 log), already in the frame's head pose.
// head_step: the HMD's yaw change over the pair; added_step: the change of
// the yaw UEVR added to the view. Their difference is the head turn the
// engine carried. A step mostly carried is the head's, one mostly not is a
// stick's (Dead Island 2), whole; a mixed one keeps what the head leaves.
inline double uevr_stick_yaw_step(double engine_step, double head_step, double added_step) noexcept {
    if (engine_step == 0) return 0;
    const double carried = uevr_wrap_degrees(head_step - added_step);
    const double magnitude = std::abs(engine_step);
    if (std::abs(carried) < 0.25 * magnitude) return engine_step;
    const double stick = uevr_wrap_degrees(engine_step - carried);
    return std::abs(stick) < 0.25 * magnitude ? 0 : stick;
}

// A camera turned about the world's up axis by degrees of UE yaw (X toward
// Y), in place: its axes rotate, its position stays.
inline UevrMatrix uevr_yaw_about_up(const UevrMatrix& m, double degrees) noexcept {
    const double r = degrees * 3.14159265358979323846 / 180.0;
    const float c = static_cast<float>(std::cos(r)), s = static_cast<float>(std::sin(r));
    UevrMatrix out = m;
    for (int row = 0; row < 3; ++row) {
        const float x = m[row * 4], y = m[row * 4 + 1];
        out[row * 4] = x * c - y * s;
        out[row * 4 + 1] = x * s + y * c;
    }
    return out;
}

// The world turn that takes the axes of camera a onto those of camera b
// (row vectors: a's axes x turn = b's axes); positions play no part.
using UevrTurn = std::array<float, 9>;
inline UevrTurn uevr_turn_between(const UevrMatrix& a, const UevrMatrix& b) noexcept {
    UevrTurn r{};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            r[i * 3 + j] = a[0 * 4 + i] * b[0 * 4 + j] + a[1 * 4 + i] * b[1 * 4 + j] + a[2 * 4 + i] * b[2 * 4 + j];
    return r;
}
// A camera's axes turned in world by turn, in place: its position stays.
inline UevrMatrix uevr_turn_in_place(const UevrMatrix& m, const UevrTurn& turn) noexcept {
    UevrMatrix out = m;
    for (int row = 0; row < 3; ++row)
        for (int j = 0; j < 3; ++j)
            out[row * 4 + j] = m[row * 4] * turn[j] + m[row * 4 + 1] * turn[3 + j] + m[row * 4 + 2] * turn[6 + j];
    return out;
}
// The turn's whole angle and its yaw about the world's up axis (UE yaw), degrees.
inline double uevr_turn_degrees(const UevrTurn& turn) noexcept {
    const double c = std::clamp((static_cast<double>(turn[0]) + turn[4] + turn[8] - 1.0) * 0.5, -1.0, 1.0);
    return std::acos(c) * 57.29577951308232;
}
inline double uevr_turn_yaw_degrees(const UevrTurn& turn) noexcept {
    return std::atan2(static_cast<double>(turn[1]), static_cast<double>(turn[0])) * 57.29577951308232;
}

// An OpenXR pose (stage space, metres).
struct UevrXrPose {
    std::array<float, 4> orientation{0, 0, 0, 1}; // x, y, z, w
    std::array<float, 3> position{};
};

// The view of one rendered eye as UEVR hands it to the engine (its
// post-CalculateStereoViewOffset location and rotation, in world units and
// degrees), with the location UEVR started from. UE5 worlds use doubles.
struct UevrEyeCamera {
    std::array<double, 3> location{};
    std::array<double, 3> rotation{}; // pitch, yaw, roll in degrees (FRotator)
    std::array<double, 3> base_location{};
    std::array<double, 3> base_rotation{}; // the engine's rotation before UEVR added the HMD's
    float world_to_meters{};
    std::uint64_t sequence{};
    std::uint64_t ticks{};
    // The eyes' poses UEVR had just located when it computed this view, i.e.
    // the pose this eye was rendered with, and their display time.
    std::array<UevrXrPose, 2> xr_eyes{};
    std::int64_t xr_time{};
    bool xr_valid{};
    // The game camera's current yaw, independently of UEVR's held eye-view
    // rotation. Optional: unrecognized camera sources retain prediction.
    double game_yaw{};
    std::uintptr_t game_camera{};
    std::uint64_t game_frame{};
    bool game_yaw_valid{};
    std::array<double, 3> game_rotation{}, orbit_target{};
    std::uintptr_t orbit_target_id{};
    bool game_rotation_valid{}, orbit_target_valid{};
    std::optional<bool> pawn_airborne{};
};

class UevrFollowedJump {
    UevrEyeCamera previous_{};
    std::optional<std::uint64_t> last_lift_ms_{};

    bool follows(const UevrEyeCamera& now) noexcept {
        const auto& prev = previous_;
        if (!prev.orbit_target_valid || !now.orbit_target_valid || !now.orbit_target_id ||
            now.orbit_target_id != prev.orbit_target_id || now.game_camera != prev.game_camera ||
            !prev.game_frame || now.game_frame <= prev.game_frame || now.game_frame - prev.game_frame != 1 ||
            !prev.sequence || now.sequence <= prev.sequence || now.sequence - prev.sequence != 1 ||
            now.ticks < prev.ticks || now.ticks - prev.ticks > 150) return false;
        const double units = now.world_to_meters;
        if (!(units > 0) || units != prev.world_to_meters) return false;
        const auto& camera = now.base_location;
        const auto& pawn = now.orbit_target;
        const double distance = std::hypot(pawn[0] - camera[0], pawn[1] - camera[1], pawn[2] - camera[2]);
        const double dx = camera[0] - prev.base_location[0], dy = camera[1] - prev.base_location[1];
        const double dz = camera[2] - prev.base_location[2], pawn_dz = pawn[2] - prev.orbit_target[2];
        const double xy = std::hypot(dx, dy), travel = std::hypot(xy, dz);
        if (!(distance > .65 * units && distance < 15 * units && travel > .005 * units && travel < .8 * units))
            return false;
        const bool shared_z = std::abs(dz) > .005 * units && std::abs(dz - pawn_dz) < .5 * std::abs(dz);
        const double drift = std::hypot((pawn[0] - prev.orbit_target[0]) - dx,
            (pawn[1] - prev.orbit_target[1]) - dy, pawn_dz - dz);
        // The standing case only needs matching height. A running jump also
        // requires matching 3D travel so an orbit around the pawn won't qualify.
        const bool standing_lift = shared_z && std::abs(dz) > xy;
        if (!standing_lift && !(drift < .5 * travel)) return false;
        // A custom movement mode can return false for IsFalling even in a
        // jump. Measured lift is sufficient; only a level draw needs a
        // positive movement report or recent uninterrupted lift evidence.
        if (shared_z || now.pawn_airborne.value_or(false)) {
            if (now.pawn_airborne.value_or(true)) last_lift_ms_ = now.ticks;
            else last_lift_ms_.reset();
            return true;
        }
        // If the game has no airborne query, a running jump still travels at
        // its apex. Only bridge a short level segment of an observed jump.
        return !now.pawn_airborne.has_value() && last_lift_ms_ && now.ticks - *last_lift_ms_ <= 150;
    }

public:
    bool observe(const UevrEyeCamera& now) noexcept {
        const bool followed = follows(now);
        if (!followed) last_lift_ms_.reset();
        previous_ = now;
        return followed;
    }
};

// FRotationMatrix axes: X forward, Y right, Z up, in world space.
inline void uevr_rotator_axes(const std::array<double, 3>& rotation,
    std::array<double, 3>& forward, std::array<double, 3>& right, std::array<double, 3>& up) noexcept {
    constexpr double rad = 3.14159265358979323846 / 180.0;
    const double sp = std::sin(rotation[0] * rad), cp = std::cos(rotation[0] * rad);
    const double sy = std::sin(rotation[1] * rad), cy = std::cos(rotation[1] * rad);
    const double sr = std::sin(rotation[2] * rad), cr = std::cos(rotation[2] * rad);
    forward = {cp * cy, cp * sy, sp};
    right = {sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, -sr * cp};
    up = {-(cr * sp * cy + sr * sy), cy * sr - cr * sp * sy, cr * cp};
}

// View-to-world of a UEVR eye, positions relative to `origin` so that large
// UE5 coordinates keep float precision.
inline UevrMatrix uevr_view_to_world(const UevrEyeCamera& camera,
    const std::array<double, 3>& origin) noexcept {
    std::array<double, 3> f{}, r{}, u{};
    uevr_rotator_axes(camera.rotation, f, r, u);
    UevrMatrix m{};
    for (int i = 0; i < 3; ++i) {
        m[0 + i] = static_cast<float>(r[i]);
        m[4 + i] = static_cast<float>(u[i]);
        m[8 + i] = static_cast<float>(f[i]);
        m[12 + i] = static_cast<float>(camera.location[i] - origin[i]);
    }
    m[15] = 1;
    return m;
}

// The game's own camera, before UEVR adds the head: what a first-person
// weapon hangs on (Dead Island 2: it stays where the body faces while the
// head turns).
inline UevrMatrix uevr_engine_to_world(const UevrEyeCamera& camera,
    const std::array<double, 3>& origin) noexcept {
    UevrEyeCamera engine = camera;
    engine.location = camera.base_location;
    engine.rotation = camera.base_rotation;
    return uevr_view_to_world(engine, origin);
}

// Both output eyes share the current gameplay camera's pivot. The game has
// already moved that pivot on this tick, even when UEVR held its rotation.
inline UevrMatrix uevr_apply_game_turn(const UevrMatrix& view, const UevrMatrix& engine,
    double pitch, double yaw, const std::array<double, 3>& base_rotation) noexcept {
    UevrEyeCamera target{};
    target.rotation = {base_rotation[0] + pitch, base_rotation[1] + yaw, base_rotation[2]};
    const auto turn = uevr_turn_between(engine, uevr_view_to_world(target, {}));
    auto out = uevr_turn_in_place(view, turn);
    for (int j = 0; j < 3; ++j) {
        out[12+j] = engine[12+j];
        for (int i = 0; i < 3; ++i) out[12+j] += (view[12+i] - engine[12+i]) * turn[3*i+j];
    }
    return out;
}

class UevrHeldCamera {
    using Angles = std::array<double, 2>; // pitch, yaw
    UevrEyeCamera first_{};
    UevrXrPose slot_{};
    UevrXrPose prev_head_{};
    bool prev_head_valid_{};
    std::array<unsigned, 2> orbit_matches_{}, rotation_matches_{}, advancing_{};

    // Keep the pawn at its measured camera-local bearing. A shoulder camera
    // can put it to one side and below centre. Resolve pitch before yaw so
    // vertical orbits do not add a spurious turn toward a side-offset pawn.
    static std::optional<Angles> orbit(const UevrEyeCamera& a, const UevrEyeCamera& b) noexcept {
        if (!a.orbit_target_valid || !b.orbit_target_valid || !a.orbit_target_id ||
            a.orbit_target_id != b.orbit_target_id || !(a.world_to_meters > 0) ||
            a.world_to_meters != b.world_to_meters) return {};
        std::array<double, 3> prev{}, now{};
        for (unsigned i = 0; i < 3; ++i) {
            prev[i] = a.orbit_target[i] - a.base_location[i];
            now[i] = b.orbit_target[i] - b.base_location[i];
        }
        const double r = std::hypot(prev[0], prev[1], prev[2]), s = std::hypot(now[0], now[1], now[2]);
        const double unit = a.world_to_meters;
        if (!(r > .65 * unit && r < 15 * unit && s > .85 * r && s < 1.15 * r &&
            std::hypot(prev[0],prev[1]) > .45 * unit)) return {};
        constexpr double rad = 3.14159265358979323846 / 180;
        const double yaw = a.base_rotation[1] * rad;
        const double forward = (prev[0]*std::cos(yaw) + prev[1]*std::sin(yaw)) / r;
        const double side = (-prev[0]*std::sin(yaw) + prev[1]*std::cos(yaw)) / r;
        const double z = prev[2] / r;
        const double sin_pitch = now[2] / (s * std::hypot(forward, z));
        if (!(forward > .25 && std::abs(sin_pitch) < .99)) return {};
        const double pitch = std::asin(sin_pitch) - std::atan2(z, forward);
        const double new_yaw = std::atan2(now[1], now[0]) - std::atan2(side, forward*std::cos(pitch) - z*std::sin(pitch));
        return Angles{pitch/rad, uevr_wrap_degrees((new_yaw - yaw)/rad)};
    }
    static bool valid_rotation(const UevrEyeCamera& c) noexcept {
        return c.game_camera && c.game_rotation_valid && std::isfinite(c.game_rotation[0]) &&
            std::isfinite(c.game_rotation[1]) && std::abs(c.game_rotation[0]) < 36000 && std::abs(c.game_rotation[1]) < 36000;
    }
    static bool quiet_head_within(const UevrXrPose& a, const UevrXrPose& b, double min_cos_sq) noexcept {
        double dot = 0, aa = 0, bb = 0;
        for (int i=0; i<4; ++i) {
            dot += double(a.orientation[i])*b.orientation[i];
            aa += double(a.orientation[i])*a.orientation[i]; bb += double(b.orientation[i])*b.orientation[i];
        }
        return aa>0 && bb>0 && dot*dot >= min_cos_sq*aa*bb;
    }
    // Head-local pitch (axis 0, OpenXR X) or yaw (axis 1, OpenXR Y) delta in
    // degrees between two OpenXR orientations, invariant to stage heading.
    static double head_axis_delta_degrees(const UevrXrPose& a, const UevrXrPose& b, unsigned axis) noexcept {
        const double ax = a.orientation[0], ay = a.orientation[1], az = a.orientation[2], aw = a.orientation[3];
        const double bx = b.orientation[0], by = b.orientation[1], bz = b.orientation[2], bw = b.orientation[3];
        const double aa = ax*ax + ay*ay + az*az + aw*aw;
        const double bb = bx*bx + by*by + bz*bz + bw*bw;
        if (!(aa > 0) || !(bb > 0)) return 180.0;
        // Relative quaternion r = conj(a) * b (scale cancels in atan2).
        const double rw =  aw*bw + ax*bx + ay*by + az*bz;
        const double rx =  aw*bx - ax*bw - ay*bz + az*by;
        const double ry =  aw*by + ax*bz - ay*bw - az*bx;
        const double comp = axis == 0 ? rx : ry;
        return 2.0 * std::atan2(std::abs(comp), std::abs(rw)) * 57.29577951308232;
    }
    static bool quiet_axis_within(const UevrXrPose& a, const UevrXrPose& b, unsigned axis, double max_deg) noexcept {
        return head_axis_delta_degrees(a, b, axis) <= max_deg;
    }
    // Pair-level head-carried rotation between the first and second eyes of the
    // same XR pose (e.g. 1st-person head-aiming where UEVR adds HMD rotation on
    // eye 0 and drops it on eye 1 while pair_turn already realigns eye 1).
    static double pair_view_turn(const UevrEyeCamera& first, const UevrEyeCamera& second) noexcept {
        return uevr_turn_degrees(uevr_turn_between(uevr_view_to_world(second, {}), uevr_view_to_world(first, {})));
    }
    static void qualify(unsigned& matches, double estimate, double actual) noexcept {
        if (!std::isfinite(estimate) || std::abs(actual) >= 20 ||
            std::abs(estimate-actual) > .35 + .20*std::abs(actual)) matches = 0;
        else if (std::abs(actual) > .25) matches = std::min(3u, matches+1);
    }
public:
    struct Correction { double pitch{}, yaw{}; unsigned source{}, axes{}; };
    std::optional<Correction> observe(const UevrEyeCamera& c, bool first_eye, bool relocated,
        const UevrXrPose& slot, bool decoupled_pitch = false) noexcept {
        if (!relocated || !c.xr_valid || !c.xr_time || !c.game_frame || !c.sequence ||
            !(std::abs(c.base_rotation[0]) <= 36000 && std::abs(c.base_rotation[1]) <= 36000 &&
              std::abs(c.base_rotation[2]) <= 36000)) {
            *this = {}; return {};
        }
        const bool same_manager = c.game_camera == first_.game_camera && (c.game_camera ||
            (c.orbit_target_id && c.orbit_target_id == first_.orbit_target_id));
        const bool linked = first_.game_frame && c.ticks >= first_.ticks && c.ticks-first_.ticks <= 150 &&
            c.game_frame > first_.game_frame && c.game_frame-first_.game_frame == (first_eye ? 2u : 1u) &&
            c.sequence > first_.sequence && c.sequence-first_.sequence == (first_eye ? 2u : 1u);
        if (first_eye) {
            if (!linked || !same_manager) {
                orbit_matches_ = {}; rotation_matches_ = {}; advancing_ = {};
                prev_head_valid_ = false;
            } else {
                prev_head_ = first_.xr_eyes[0];
                prev_head_valid_ = first_.xr_valid;
                const auto angle = orbit(first_, c);
                for (unsigned axis=0; axis<2; ++axis) {
                    const double actual = uevr_wrap_degrees(c.base_rotation[axis] - first_.base_rotation[axis]);
                    if (angle) qualify(orbit_matches_[axis], (*angle)[axis], actual);
                    else orbit_matches_[axis] = 0;
                    if (valid_rotation(c) && valid_rotation(first_))
                        qualify(rotation_matches_[axis], uevr_wrap_degrees(c.game_rotation[axis]-first_.game_rotation[axis]), actual);
                    else rotation_matches_[axis] = 0;
                    if (!rotation_matches_[axis]) advancing_[axis] = 0;
                }
            }
            first_ = c; slot_ = slot; return {};
        }
        // Reject globally on fast 3D head whip turns or when eye 0 and eye 1
        // already carry a head-driven pair_turn (1st-person HMD-aiming profiles
        // where game_rotation reflects the head turn pair_turn already applied).
        // Per-axis head quietness (0.35 / 0.50 / 0.60 deg) is enforced below so
        // casual horizontal head turns do not abruptly drop vertical pitch
        // tracking in 3rd-person games (e.g. Hogwarts Legacy).
        constexpr double kWhipSlotCosSq = .99952408;   // at most 2.50 deg 3D step slot_ -> slot
        constexpr double kWhipSpanCosSq = .99906725;   // at most 3.50 deg 3D span
        constexpr double kQuietSlotCosSq = .99999067;  // at most .35 deg 3D step (yaw)
        constexpr double kPairQuietCosSq = .99998096;  // at most .50 deg 3D over prior pair (yaw)
        constexpr double kSlotSpanCosSq = .99997258;   // at most .60 deg 3D render -> slot (yaw)
        if (!linked || !same_manager || first_.xr_time != c.xr_time ||
            !quiet_head_within(slot_, slot, kWhipSlotCosSq) ||
            (prev_head_valid_ && !quiet_head_within(prev_head_, first_.xr_eyes[0], kWhipSpanCosSq)) ||
            !quiet_head_within(first_.xr_eyes[0], slot_, kWhipSpanCosSq) ||
            !quiet_head_within(first_.xr_eyes[0], slot, kWhipSpanCosSq) ||
            pair_view_turn(first_, c) > .08) return {};
        const bool yaw_head_quiet = quiet_head_within(slot_, slot, kQuietSlotCosSq) &&
            (!prev_head_valid_ || quiet_head_within(prev_head_, first_.xr_eyes[0], kPairQuietCosSq)) &&
            quiet_head_within(first_.xr_eyes[0], slot_, kSlotSpanCosSq) &&
            quiet_head_within(first_.xr_eyes[0], slot, kSlotSpanCosSq);
        const bool pitch_head_quiet = !decoupled_pitch &&
            quiet_axis_within(slot_, slot, 0, 0.35) &&
            (!prev_head_valid_ || quiet_axis_within(prev_head_, first_.xr_eyes[0], 0, 0.50)) &&
            quiet_axis_within(first_.xr_eyes[0], slot_, 0, 0.60) &&
            quiet_axis_within(first_.xr_eyes[0], slot, 0, 0.60);
        const auto angle = orbit(first_, c);
        Correction out{};
        for (unsigned axis=0; axis<2; ++axis) {
            if (axis == 0 ? !pitch_head_quiet : !yaw_head_quiet) continue;
            if (std::abs(uevr_wrap_degrees(c.base_rotation[axis]-first_.base_rotation[axis])) > .02) continue;
            const bool can_orbit = angle && orbit_matches_[axis] >= 2 && std::abs((*angle)[axis]) < 20;
            double observed = 0;
            bool can_measure = valid_rotation(c) && valid_rotation(first_) && rotation_matches_[axis] >= 2;
            if (can_measure) {
                observed = uevr_wrap_degrees(c.game_rotation[axis]-first_.game_rotation[axis]);
                if (std::abs(observed) >= 20) advancing_[axis] = 0;
                else if (std::abs(observed) > .1) advancing_[axis] = std::min(2u,advancing_[axis]+1);
                can_measure = advancing_[axis] >= 2;
            }
            // Some camera managers publish the pair-held rotation too. An
            // independently validated orbit still follows the current tick.
            if (can_orbit && std::abs(observed)<.05 && std::abs((*angle)[axis])>.5) can_measure = false;
            if (!can_measure && !can_orbit) continue;
            const double degrees = can_measure ? observed : (*angle)[axis];
            (axis == 0 ? out.pitch : out.yaw) = degrees;
            out.axes |= 1u << axis; out.source |= can_measure ? 1u : 2u;
        }
        return out.axes ? std::optional<Correction>{out} : std::nullopt;
    }
};

// Reversed infinite projection of a field given by the tangents of its edges.
inline UevrMatrix uevr_projection_tangents(float l, float r, float u, float d, float near_plane) noexcept {
    UevrMatrix m{};
    m[0] = 2 / (r - l);
    m[8] = -(r + l) / (r - l);
    m[5] = 2 / (u - d);
    m[9] = -(u + d) / (u - d);
    m[11] = 1;
    m[14] = near_plane;
    return m;
}

// Reversed infinite projection of an OpenXR field of view (radians).
inline UevrMatrix uevr_projection(float angle_left, float angle_right,
    float angle_up, float angle_down, float near_plane) noexcept {
    return uevr_projection_tangents(std::tan(angle_left), std::tan(angle_right),
        std::tan(angle_up), std::tan(angle_down), near_plane);
}

// UEVR submits each AFR eye as a rectangle of its image (its view bounds crop
// the asymmetric field), while the game rendered, and DLSS reconstructed, the
// whole image. The submitted field belongs to the rectangle; the whole image's
// field extends it at the same tangent per pixel (rows run top to bottom).
struct UevrTangents { float left{}, right{}, up{}, down{}; };
inline UevrTangents uevr_image_tangents(float angle_left, float angle_right, float angle_up,
    float angle_down, int offset_x, int offset_y, int width, int height,
    std::uint32_t image_width, std::uint32_t image_height) noexcept {
    const float l = std::tan(angle_left), r = std::tan(angle_right);
    const float u = std::tan(angle_up), d = std::tan(angle_down);
    if (width <= 0 || height <= 0) return {l, r, u, d};
    const float sx = (r - l) / static_cast<float>(width);
    const float sy = (u - d) / static_cast<float>(height);
    UevrTangents t{};
    t.left = l - static_cast<float>(offset_x) * sx;
    t.right = t.left + static_cast<float>(image_width) * sx;
    t.up = u + static_cast<float>(offset_y) * sy;
    t.down = t.up - static_cast<float>(image_height) * sy;
    return t;
}

inline std::array<float, 9> uevr_quaternion_matrix(std::array<float, 4> q) noexcept {
    const float n = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (n > 0) for (auto& v : q) v /= n;
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    // Column-vector rotation R (v' = R v), row-major storage.
    return {1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w),
            2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w),
            2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)};
}

// Maps destination-eye view coordinates to source-eye view coordinates (UE
// axes, row vectors), from the two eyes' OpenXR poses of one instant.
// `units_per_metre` turns OpenXR metres into world units.
inline UevrMatrix uevr_eye_to_eye(const UevrXrPose& source, const UevrXrPose& destination,
    float units_per_metre) noexcept {
    const auto rs = uevr_quaternion_matrix(source.orientation);
    const auto rd = uevr_quaternion_matrix(destination.orientation);
    // OpenXR view coordinates: R_s^T R_d (column vectors) takes destination to source.
    std::array<float, 9> rel{};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
            float s = 0;
            for (int k = 0; k < 3; ++k) s += rs[k * 3 + i] * rd[k * 3 + j];
            rel[i * 3 + j] = s;
        }
    std::array<float, 3> delta{destination.position[0] - source.position[0],
        destination.position[1] - source.position[1], destination.position[2] - source.position[2]};
    std::array<float, 3> t{};
    for (int i = 0; i < 3; ++i)
        t[i] = rs[0 * 3 + i] * delta[0] + rs[1 * 3 + i] * delta[1] + rs[2 * 3 + i] * delta[2];
    // UE view axes flip OpenXR's z (forward instead of back): F rel F, F t.
    constexpr float flip[3]{1, 1, -1};
    UevrMatrix m{};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j)
            m[j * 4 + i] = flip[i] * rel[i * 3 + j] * flip[j]; // row-vector: transpose
    for (int i = 0; i < 3; ++i) m[12 + i] = flip[i] * t[i] * units_per_metre;
    m[15] = 1;
    return m;
}

// UEVR reports each eye's view without saying which eye it is, and in AFR the
// engine always asks for the same view index. The eye is told from what UEVR
// added to the engine's own location: the head offset is common to both eyes
// of a pair, the eye separation is not, so the change of that addition from
// the previous view, along this view's right axis, is +IPD going left to right
// and -IPD going right to left, whatever the player's own motion (the engine
// location moves with the player and is subtracted out). Each view is decided
// on its own: a parity vote over the sequence locked onto the wrong eye after
// a missed or doubled view (Dead Island 2, 2026-11-02 18:24) and stayed there.
class UevrEyePhase {
public:
    // The eye of this view (0 left, 1 right), when the change is clear.
    std::optional<unsigned> observe(const UevrEyeCamera& camera, float min_separation_units) noexcept {
        std::array<double, 3> f{}, r{}, u{};
        uevr_rotator_axes(camera.rotation, f, r, u);
        const std::array<double, 3> added{camera.location[0] - camera.base_location[0],
            camera.location[1] - camera.base_location[1], camera.location[2] - camera.base_location[2]};
        std::optional<unsigned> eye;
        last_separation_ = 0;
        if (previous_valid_) {
            double s = 0;
            for (int i = 0; i < 3; ++i) s += (added[i] - previous_added_[i]) * r[i];
            last_separation_ = std::isfinite(s) ? s : 0;
            if (std::isfinite(s) && std::abs(s) >= min_separation_units) {
                // Physical: the viewpoint further to the right is the right eye,
                // whichever swapchain UEVR copies its image into. In Dead Island 2
                // under PureDark's fork the first frame of each pair, which UEVR
                // puts in the left eye's swapchain, is the right viewpoint (its
                // location is +IPD along right of the previous view, and the real
                // images show the left swapchain's content to the LEFT of the
                // right swapchain's, by a disparity that grows with nearness).
                eye = s > 0 ? 1u : 0u;
                ++decided_[*eye];
            }
        }
        previous_added_ = added;
        previous_valid_ = true;
        return eye;
    }
    void reset() noexcept { previous_valid_ = false; decided_ = {}; last_separation_ = 0; }
    // Views decided left and right so far, and the last separation (world units).
    [[nodiscard]] std::array<std::uint64_t, 2> decided() const noexcept { return decided_; }
    [[nodiscard]] double last_separation() const noexcept { return last_separation_; }

private:
    std::array<double, 3> previous_added_{};
    bool previous_valid_{};
    std::array<std::uint64_t, 2> decided_{};
    double last_separation_{};
};

// Views waiting for their rendered frame. UE's game thread runs ahead of the
// render thread that releases the eye images, one view per rendered frame, so
// the views and the releases stay in lockstep: a release takes the oldest view
// still young enough to be its frame's. Every view is queued, decided eye or
// not (eye 2), to keep that order. Taking by eye label instead threw the
// right view away whenever the label disagreed with the swapchain (Dead
// Island 2, 2026-11-02 18:24).
class UevrEyeCameraQueue {
public:
    struct Taken { UevrEyeCamera camera; unsigned eye; };
    void push(const UevrEyeCamera& camera, unsigned eye) {
        if (!entries_.empty() && camera.xr_valid && camera.xr_time > 0 && camera.world_to_meters > 0) {
            auto& previous = entries_.back();
            // Both views of an AFR pair use one sampled head pose. Resolve
            // their labels together, independently of the head movement at
            // the transition from the preceding pair. Camera-local right
            // axes also remove changes in the engine's base rotation.
            double stereo_rotation = 0;
            for (unsigned i = 0; i < 4; ++i)
                stereo_rotation += double(camera.xr_eyes[0].orientation[i]) * camera.xr_eyes[1].orientation[i];
            if (previous.camera.xr_valid && previous.camera.xr_time == camera.xr_time &&
                previous.camera.world_to_meters == camera.world_to_meters && std::abs(stereo_rotation) > 0.99999) {
                const auto lateral = [](const UevrEyeCamera& view) {
                    std::array<double, 3> forward{}, right{}, up{};
                    uevr_rotator_axes(view.rotation, forward, right, up);
                    double result = 0;
                    for (unsigned i = 0; i < 3; ++i)
                        result += (view.location[i] - view.base_location[i]) * right[i];
                    return result;
                };
                const double separation = lateral(camera) - lateral(previous.camera);
                const double minimum = std::max(0.02, double(camera.world_to_meters) * 0.02);
                if (std::isfinite(separation) && std::abs(separation) >= minimum) {
                    eye = separation > 0 ? 1u : 0u;
                    previous.eye = 1u - eye;
                }
            }
        }
        entries_.push_back({camera, eye});
        while (entries_.size() > kCapacity) entries_.pop_front();
    }
    // The oldest view of eye still young enough to be its frame's; views
    // queued before it are dropped, newer ones kept. Ordered matching alone
    // (take_oldest) stays one view off forever once a view is lost, and every
    // reconstruction then used the other eye's camera, mirrored (Dead Island
    // 2, 2026-11-02 22:05, after a hitch at 48 s). Undecided views are skipped.
    std::optional<Taken> take_eye(unsigned eye, std::uint64_t now_ticks, std::uint64_t max_age_ticks,
        std::int64_t latest_pose_time = 0) {
        for (std::size_t i = 0; i < entries_.size(); ++i) {
            const auto& entry = entries_[i];
            if (entry.eye != eye) continue;
            if (now_ticks >= entry.camera.ticks && now_ticks - entry.camera.ticks > max_age_ticks) continue;
            if (latest_pose_time > 0 && entry.camera.xr_valid && entry.camera.xr_time > latest_pose_time) continue;
            const Taken taken{entry.camera, entry.eye};
            entries_.erase(entries_.begin(), entries_.begin() + static_cast<std::ptrdiff_t>(i) + 1);
            return taken;
        }
        // None: drop only what has aged out, keep the newer views for their own releases.
        while (!entries_.empty() && now_ticks >= entries_.front().camera.ticks &&
            now_ticks - entries_.front().camera.ticks > max_age_ticks) entries_.pop_front();
        return std::nullopt;
    }
    std::optional<Taken> take_oldest(std::uint64_t now_ticks, std::uint64_t max_age_ticks) {
        while (!entries_.empty()) {
            const auto entry = entries_.front();
            entries_.pop_front();
            if (now_ticks >= entry.camera.ticks && now_ticks - entry.camera.ticks > max_age_ticks) continue;
            return Taken{entry.camera, entry.eye};
        }
        return std::nullopt;
    }
    std::optional<UevrEyeCamera> take(unsigned eye, std::uint64_t now_ticks, std::uint64_t max_age_ticks) {
        while (!entries_.empty()) {
            const auto entry = entries_.front();
            entries_.pop_front();
            if (entry.eye != eye) continue;
            if (now_ticks >= entry.camera.ticks && now_ticks - entry.camera.ticks > max_age_ticks) continue;
            return entry.camera;
        }
        return std::nullopt;
    }
    [[nodiscard]] const UevrEyeCamera* front() const noexcept { return entries_.empty() ? nullptr : &entries_.front().camera; }
    void clear() noexcept { entries_.clear(); }
    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }

private:
    struct Entry { UevrEyeCamera camera; unsigned eye; };
    static constexpr std::size_t kCapacity = 8;
    std::deque<Entry> entries_;
};

// Un-freezes UEVR AFR's pair-held stick yaw and pitch on the pair's second eye
// when AER Frame Gen is active, so Eye 1 renders at its actual second-tick
// camera orientation (matching its world tick, as in Luke Ross AER) instead of
// Eye 0's held base rotation.
// Pure CPU state machine: no game objects or GPU state are retained.
class UevrAerPairYaw {
public:
    struct Decision {
        bool apply{};
        double delta{};
        bool apply_pitch{};
        double delta_pitch{};
        unsigned status{}; // 1:second_eye 2:base_held 4:qualified 8:applied 16:same_draw_repeat 32:first_eye 64:pitch_applied
        unsigned matches{};
    };

    void reset() noexcept { *this = {}; }

    Decision observe(double base_yaw, std::int64_t xr_time, bool xr_valid,
        double game_yaw, std::uintptr_t game_camera, std::uint64_t game_frame,
        bool game_yaw_valid,
        double base_pitch = 0.0, double game_pitch = 0.0,
        bool game_pitch_valid = false, bool decoupled_pitch = false,
        bool late_sync = false, unsigned prev_post_eye = 2) noexcept {
        Decision out{};
        if (!std::isfinite(base_yaw) || (!late_sync && (!xr_valid || xr_time <= 0)) ||
            (late_sync && game_frame == 0)) {
            reset();
            return out;
        }
        const bool pitch_input_ok = !decoupled_pitch && game_pitch_valid &&
            std::isfinite(base_pitch) && std::isfinite(game_pitch);
        // Idempotent within a single UE viewport Draw (e.g. reflection/capture view).
        if (game_frame && applied_frame_ == game_frame && (late_sync || xr_time == pair_xr_time_)) {
            out.matches = matches_;
            out.status = 1u | 16u | (applied_valid_ ? (2u | 4u | 8u) : 0u);
            if (applied_valid_ && std::abs(uevr_wrap_degrees(base_yaw - applied_base_yaw_)) < 1e-3) {
                out.apply = true;
                out.delta = applied_delta_;
            }
            if (applied_pitch_valid_ && pitch_input_ok &&
                std::abs(uevr_wrap_degrees(base_pitch - applied_base_pitch_)) < 1e-3) {
                out.apply_pitch = true;
                out.delta_pitch = applied_pitch_delta_;
                out.status |= 64u;
            }
            return out;
        }
        // Duplicate call during the pair's first Draw: keep Eye 0 unmodified.
        if (pair_valid_ && game_frame == pair_game_frame_ && (late_sync || xr_time == pair_xr_time_)) {
            out.matches = matches_;
            out.status = 16u;
            return out;
        }
        bool is_second_eye = false;
        if (late_sync) {
            if (prev_post_eye > 1u) {
                // Wait until UevrEyePhase identifies the previous rendered eye.
                pair_valid_ = false;
                applied_frame_ = 0;
                applied_valid_ = false;
                applied_pitch_valid_ = false;
                prev_draw_valid_ = true;
                prev_draw_frame_ = game_frame;
                prev_draw_base_yaw_ = base_yaw;
                prev_draw_game_yaw_ = game_yaw;
                prev_draw_camera_ = game_camera;
                prev_draw_game_valid_ = game_yaw_valid && game_camera && std::isfinite(game_yaw);
                out.matches = matches_;
                return out;
            }
            const unsigned cur_eye = 1u - prev_post_eye;
            // Self-correct if a UEVR profile swaps which physical eye holds base_yaw.
            if (cur_eye != late_second_eye_ && prev_draw_valid_ && game_frame == prev_draw_frame_ + 1 &&
                prev_draw_game_valid_ && game_yaw_valid && game_camera && game_camera == prev_draw_camera_ &&
                std::isfinite(game_yaw) &&
                std::abs(uevr_wrap_degrees(base_yaw - prev_draw_base_yaw_)) < 1e-3 &&
                std::abs(uevr_wrap_degrees(game_yaw - prev_draw_game_yaw_)) > 0.25) {
                late_second_eye_ = cur_eye;
                pair_valid_ = false;
                applied_frame_ = 0;
                applied_valid_ = false;
                applied_pitch_valid_ = false;
                prev_draw_frame_ = game_frame;
                prev_draw_base_yaw_ = base_yaw;
                prev_draw_game_yaw_ = game_yaw;
                prev_draw_camera_ = game_camera;
                prev_draw_game_valid_ = true;
                out.matches = matches_;
                return out;
            }
            is_second_eye = (cur_eye == late_second_eye_);
            if (is_second_eye && !(pair_valid_ && game_frame == pair_game_frame_ + 1)) {
                prev_draw_valid_ = true;
                prev_draw_frame_ = game_frame;
                prev_draw_base_yaw_ = base_yaw;
                prev_draw_game_yaw_ = game_yaw;
                prev_draw_camera_ = game_camera;
                prev_draw_game_valid_ = game_yaw_valid && game_camera && std::isfinite(game_yaw);
                out.matches = matches_;
                return out;
            }
            prev_draw_valid_ = true;
            prev_draw_frame_ = game_frame;
            prev_draw_base_yaw_ = base_yaw;
            prev_draw_game_yaw_ = game_yaw;
            prev_draw_camera_ = game_camera;
            prev_draw_game_valid_ = game_yaw_valid && game_camera && std::isfinite(game_yaw);
        } else {
            is_second_eye = pair_valid_ && xr_time == pair_xr_time_ && game_frame > pair_game_frame_;
        }
        if (is_second_eye) {
            out.status |= 1u;
            out.matches = matches_;
            applied_frame_ = game_frame;
            applied_base_yaw_ = base_yaw;
            applied_delta_ = 0;
            applied_valid_ = false;
            applied_base_pitch_ = base_pitch;
            applied_pitch_delta_ = 0;
            applied_pitch_valid_ = false;
            const bool base_held = std::abs(uevr_wrap_degrees(base_yaw - pair_base_yaw_)) < 1e-3;
            if (base_held) out.status |= 2u;
            const bool qualified = pair_game_valid_ && game_yaw_valid && matches_ >= 2 &&
                game_camera && game_camera == pair_game_camera_ && std::isfinite(game_yaw);
            if (qualified) out.status |= 4u;
            if (base_held && qualified) {
                const double delta = uevr_wrap_degrees(game_yaw - pair_game_yaw_);
                if (std::isfinite(delta) && std::abs(delta) < 30.0) {
                    out.delta = delta;
                    if (std::abs(delta) > 1e-4) {
                        out.apply = true;
                        out.status |= 8u;
                        applied_delta_ = delta;
                        applied_valid_ = true;
                    }
                }
            }
            const bool base_pitch_held = pitch_input_ok &&
                std::abs(uevr_wrap_degrees(base_pitch - pair_base_pitch_)) < 1e-3;
            const bool pitch_qualified = pitch_input_ok && pair_pitch_valid_ && pitch_matches_ >= 2 &&
                game_camera && game_camera == pair_game_camera_;
            if (base_pitch_held && pitch_qualified) {
                const double dp = uevr_wrap_degrees(game_pitch - pair_game_pitch_);
                if (std::isfinite(dp) && std::abs(dp) < 30.0 &&
                    std::abs(uevr_wrap_degrees(base_pitch + dp)) <= 89.5) {
                    out.delta_pitch = dp;
                    if (std::abs(dp) > 1e-4) {
                        out.apply_pitch = true;
                        out.status |= 64u;
                        applied_pitch_delta_ = dp;
                        applied_pitch_valid_ = true;
                    }
                }
            }
            return out;
        }
        // Pair's first eye (new OpenXR pose sample or Late-sync Eye 0).
        out.status |= 32u;
        applied_frame_ = 0;
        applied_valid_ = false;
        applied_delta_ = 0;
        applied_pitch_valid_ = false;
        applied_pitch_delta_ = 0;
        pair_xr_time_ = xr_time;
        pair_base_yaw_ = base_yaw;
        pair_game_frame_ = game_frame;
        pair_valid_ = true;
        const std::uintptr_t previous_camera = pair_game_camera_;
        pair_game_valid_ = game_yaw_valid && game_camera && game_frame && std::isfinite(game_yaw);
        if (pair_game_valid_) {
            const double offset = uevr_wrap_degrees(base_yaw - game_yaw);
            if (previous_camera == game_camera && matches_ > 0 &&
                std::abs(uevr_wrap_degrees(offset - offset_)) < 0.25) {
                matches_ = std::min(3u, matches_ + 1u);
            } else {
                matches_ = 1;
            }
            offset_ = offset;
            pair_game_camera_ = game_camera;
            pair_game_yaw_ = game_yaw;
        } else {
            matches_ = 0;
            pair_game_camera_ = 0;
            pair_game_yaw_ = 0;
        }
        pair_pitch_valid_ = pitch_input_ok && game_camera && game_frame;
        if (pair_pitch_valid_) {
            const double poff = uevr_wrap_degrees(base_pitch - game_pitch);
            if (previous_camera == game_camera && pitch_matches_ > 0 &&
                std::abs(uevr_wrap_degrees(poff - pitch_offset_)) < 0.25) {
                pitch_matches_ = std::min(3u, pitch_matches_ + 1u);
            } else {
                pitch_matches_ = 1;
            }
            pitch_offset_ = poff;
            pair_base_pitch_ = base_pitch;
            pair_game_pitch_ = game_pitch;
        } else {
            pitch_matches_ = 0;
            pair_base_pitch_ = 0;
            pair_game_pitch_ = 0;
        }
        out.matches = matches_;
        return out;
    }

private:
    std::int64_t pair_xr_time_{};
    double pair_base_yaw_{};
    double pair_game_yaw_{};
    double offset_{};
    double pair_base_pitch_{};
    double pair_game_pitch_{};
    double pitch_offset_{};
    std::uintptr_t pair_game_camera_{};
    std::uint64_t pair_game_frame_{};
    unsigned matches_{};
    unsigned pitch_matches_{};
    bool pair_valid_{};
    bool pair_game_valid_{};
    bool pair_pitch_valid_{};
    std::uint64_t applied_frame_{};
    double applied_base_yaw_{};
    double applied_delta_{};
    bool applied_valid_{};
    double applied_base_pitch_{};
    double applied_pitch_delta_{};
    bool applied_pitch_valid_{};
    unsigned late_second_eye_{1u};
    bool prev_draw_valid_{};
    std::uint64_t prev_draw_frame_{};
    double prev_draw_base_yaw_{};
    double prev_draw_game_yaw_{};
    std::uintptr_t prev_draw_camera_{};
    bool prev_draw_game_valid_{};
};

// Target half-pair game-thread spacing for UEVR AFR under AER Frame Gen:
// 1 display period for 2X (2-period pair), 2 display periods for 4X (4-period pair).
inline std::int64_t uevr_aer_half_pair_ns(std::int64_t display_period_ns,
    bool independent_pacing, bool aer_4x) noexcept {
    if (display_period_ns < 4'000'000 || display_period_ns > 25'000'000) return 0;
    const std::int64_t half = display_period_ns * ((independent_pacing && aer_4x) ? 2LL : 1LL);
    return std::min<std::int64_t>(half, 40'000'000);
}

// Adaptive Eye 0 -> Eye 1 half-pair sleep budget for UEVR AFR under AER FG.
// Tracks post-wake -> Eye 1 Draw game-thread tick overhead up to min(half_pair, 16 ms)
// so heavy UE5 CPU frames do not oversleep (and drop to 0 sleep when CPU-bound),
// while ignoring >24 ms hitches/loading stalls.
class UevrAerHalfPairPacer {
public:
    static constexpr std::int64_t kMaxObservedGapNs = 24'000'000;
    static constexpr std::int64_t kMaxOverheadClampNs = 16'000'000;

    void reset() noexcept { tick_overhead_ns_ = 0; }

    void observe_wake_to_draw(std::int64_t gap_ns, std::int64_t half_pair_ns) noexcept {
        if (gap_ns < 0 || gap_ns > kMaxObservedGapNs) return;
        const std::int64_t ceiling = std::max<std::int64_t>(
            kMaxOverheadClampNs, std::min<std::int64_t>(half_pair_ns, kMaxObservedGapNs));
        const std::int64_t clamped = std::clamp<std::int64_t>(gap_ns, 0, ceiling);
        tick_overhead_ns_ = tick_overhead_ns_ > 0
            ? (tick_overhead_ns_ * 3 + clamped + 2) / 4 : clamped;
    }

    [[nodiscard]] std::int64_t desired_wait_from_draw_start_ns(std::int64_t half_pair_ns) const noexcept {
        if (half_pair_ns < 4'000'000 || half_pair_ns > 40'000'000) return 0;
        return std::max<std::int64_t>(0, half_pair_ns - tick_overhead_ns_);
    }

    [[nodiscard]] std::int64_t tick_overhead_ns() const noexcept { return tick_overhead_ns_; }

private:
    std::int64_t tick_overhead_ns_{};
};

// Once both UGameViewportClient::Draw hooks are registered and observed live,
// ignore CalculateStereoViewOffset queries outside Draw (e.g. gameplay Tick or
// audio-listener queries in Hogwarts Legacy). Pushing those extra views into
// UevrEyeCameraQueue advances camera.sequence by +2 per eye and trips
// uevr_afr_source_gap on every frame, wiping OSR temporal history.
inline bool uevr_accept_view_offset_call(bool draw_hooks_paired, bool draw_seen,
    unsigned viewport_draw_depth) noexcept {
    return !(draw_hooks_paired && draw_seen && viewport_draw_depth == 0);
}

// Snap an OSR frame's target display time to the native runtime's vsync grid.
// Under Independent pacing, virtual WaitFrame predictions omit queued FIFO
// depth (pending * period), so without a pending floor the snap can land on an
// already-queued packet's slot (one full period early). Keep consecutive
// snapped slots strictly advancing by at least one period when prior OSR
// frames are still queued or recently delivered.
inline std::pair<std::int64_t, bool> uevr_snap_osr_slot_time(
    std::int64_t application_display_time,
    std::int64_t last_native_display_time,
    std::int64_t display_period,
    std::size_t pending_packets,
    std::int64_t last_delivered_display_time,
    bool independent_pacing,
    double snap_bias = 0.4) noexcept {
    if (display_period <= 0 || application_display_time <= 0 || last_native_display_time <= 0)
        return {application_display_time, false};
    const double periods =
        static_cast<double>(application_display_time - last_native_display_time) /
        static_cast<double>(display_period);
    const std::int64_t floor_k = independent_pacing
        ? static_cast<std::int64_t>(pending_packets) + 1
        : std::int64_t{1};
    std::int64_t k = std::max(floor_k,
        static_cast<std::int64_t>(std::floor(periods + snap_bias + 0.5)));
    std::int64_t grid = last_native_display_time + k * display_period;
    if (independent_pacing && last_delivered_display_time > 0 &&
        grid <= last_delivered_display_time + display_period / 4 &&
        last_delivered_display_time - last_native_display_time <= 2 * display_period) {
        const std::int64_t delta = last_delivered_display_time + display_period - last_native_display_time;
        const std::int64_t needed = (delta + display_period / 2) / display_period;
        if (needed > k && needed <= floor_k + 2) {
            k = needed;
            grid = last_native_display_time + k * display_period;
        }
    }
    const std::int64_t max_ahead = independent_pacing
        ? (static_cast<std::int64_t>(pending_packets) + 2) * display_period
        : display_period;
    if (k >= 1 && grid >= application_display_time - display_period &&
        grid <= application_display_time + max_ahead)
        return {grid, true};
    return {application_display_time, false};
}
}  // namespace xrfg
