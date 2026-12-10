#include "xrfg/uevr_afr_osr.hpp"

#include <cmath>
#include <cstdio>

namespace {
int failures = 0;
void check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); ++failures; }
}
bool near(double a, double b, double tolerance = 1e-4) { return std::abs(a - b) <= tolerance; }

std::array<float, 4> transform(const xrfg::UevrMatrix& m, std::array<float, 4> v) {
    std::array<float, 4> r{};
    for (int j = 0; j < 4; ++j)
        for (int k = 0; k < 4; ++k) r[j] += v[k] * m[k * 4 + j];
    return r;
}

struct OrbitSequence {
    xrfg::UevrHeldCamera held;
    std::uint64_t frame{};
    std::int64_t pair_time{};
    xrfg::UevrEyeCamera second{};
    xrfg::UevrXrPose slot{};

    // The UE camera is already at its *current* point on an orbit. On the
    // second render UEVR can still supply the first render's base rotation.
    // The large world coordinates also exercise a game using a floating origin.
    static constexpr std::array<double, 3> subject{480100.0, -315200.0, 9160.0};

    xrfg::UevrEyeCamera sample(bool first, double actual_pitch, double actual_yaw,
        double held_pitch, double held_yaw, bool rotation, bool target) {
        xrfg::UevrEyeCamera c{};
        c.game_frame = c.sequence = ++frame;
        if (first) pair_time += 22'222'222;
        c.ticks = 1000 + frame * 11;
        c.xr_time = pair_time;
        c.world_to_meters = 100;
        c.xr_valid = true;
        c.game_camera = 71;
        c.game_rotation_valid = rotation;
        c.game_yaw_valid = rotation;
        c.game_yaw = actual_yaw;
        c.game_rotation = {actual_pitch, actual_yaw, 0};
        c.orbit_target_valid = target;
        c.orbit_target_id = 89;
        c.orbit_target = subject;
        c.base_rotation = {held_pitch, held_yaw, 0};
        c.rotation = c.base_rotation;
        std::array<double,3> forward{}, right{}, up{};
        xrfg::uevr_rotator_axes({actual_pitch, actual_yaw, 0}, forward, right, up);
        for (int j = 0; j < 3; ++j) {
            c.base_location[j] = subject[j] - 225 * forward[j] + 38 * right[j] + 24 * up[j];
            c.location[j] = c.base_location[j] + (first ? -3.2 : 3.2) * right[j];
        }
        c.xr_eyes[0].position = {-.032F, 1.65F, .03F};
        c.xr_eyes[1].position = {.032F, 1.65F, .03F};
        slot = c.xr_eyes[first ? 0 : 1];
        return c;
    }

    auto pair(double pitch, double yaw, double dp, double dy, bool rotation, bool target) {
        const auto first = sample(true, pitch, yaw, pitch, yaw, rotation, target);
        check(!held.observe(first, true, true, slot), "first eye retains the game view");
        second = sample(false, pitch + dp, yaw + dy, pitch, yaw, rotation, target);
        return held.observe(second, false, true, slot);
    }
};

void held_orbit_test(bool use_rotation, bool use_target, double pitch_step, double yaw_step) {
    OrbitSequence seq;
    for (int i = 0; i < 6; ++i)
        seq.pair(2 * i * pitch_step, 2 * i * yaw_step, pitch_step, yaw_step, use_rotation, use_target);
    auto check_turn = [&](double pitch, double yaw, double dp, double dy) {
        const auto correction = seq.pair(pitch, yaw, dp, dy, use_rotation, use_target);
        check(correction.has_value(), "validated moving source supplies a held-eye correction");
        if (!correction) return;
        check(near(correction->pitch, dp, .06) && near(correction->yaw, dy, .06),
            "held-eye correction matches current motion including a stop or reversal");
        check(correction->source == (use_rotation ? 1u : 2u), "held-eye correction identifies the verified source");

        // Add independent head translation and rotation before correction.
        // The analytic camera carries the same local tracking into its true
        // engine basis; neither eye may add the orbit translation a second time.
        const auto engine = xrfg::uevr_engine_to_world(seq.second, OrbitSequence::subject);
        auto actual_camera = seq.second; actual_camera.base_rotation = {pitch + dp, yaw + dy, 0};
        const auto actual_engine = xrfg::uevr_engine_to_world(actual_camera, OrbitSequence::subject);
        const auto projection = xrfg::uevr_projection(-.765135F,.765135F,.686595F,-.686595F,10);
        xrfg::UevrXrPose tracking{}; tracking.orientation = {0, .04361939F, 0, .99904822F};
        for (float eye : {-.032F,.032F}) {
            tracking.position = {eye + .09F, .04F, -.07F};
            const auto eye_local = xrfg::uevr_eye_to_eye({}, tracking, 100);
            const auto view = xrfg::uevr_multiply(eye_local, engine);
            const auto expected = xrfg::uevr_multiply(eye_local, actual_engine);
            const auto composed = xrfg::uevr_apply_game_turn(view, engine, correction->pitch, correction->yaw,
                seq.second.base_rotation);
            for (const auto& point : std::array<std::array<float,4>,2>{{{0,0,0,1},{250,40,65,1}}}) {
                const auto clip = transform(projection, transform(xrfg::uevr_rigid_inverse(composed), point));
                const auto ref = transform(projection, transform(xrfg::uevr_rigid_inverse(expected), point));
                check(std::abs(clip[0]/clip[3]-ref[0]/ref[3])*1598 < 1 &&
                      std::abs(clip[1]/clip[3]-ref[1]/ref[3])*1364 < 1,
                    "stationary pawn and environment project within one pixel with tracked stereo eyes");
            }
        }
    };
    check_turn(12*pitch_step,12*yaw_step,pitch_step,yaw_step);
    check_turn(14*pitch_step,14*yaw_step,-pitch_step,-yaw_step);
    check_turn(12*pitch_step,12*yaw_step,0,0);
}

void held_orbit_rejections() {
    OrbitSequence seq;
    for (int i=0;i<6;++i) seq.pair(0,4*i,0,2,true,true);
    const auto first = seq.sample(true,0,24,0,24,true,true);
    seq.held.observe(first,true,true,seq.slot);
    const auto second = seq.sample(false,0,26,0,24,true,true);
    auto rejects = [&](xrfg::UevrEyeCamera other, bool relocated) {
        auto held = seq.held;
        return !held.observe(other,false,relocated,seq.slot);
    };
    xrfg::UevrHeldCamera unpaired;
    check(!unpaired.observe(second,false,true,seq.slot), "an isolated second view cannot supply an orbit anchor");
    auto moved_head = seq.slot;
    moved_head.orientation = {0, .04361939F, 0, .99904822F};
    auto isolated = seq.held;
    check(!isolated.observe(second,false,true,moved_head), "live head turning cannot be consumed as stick movement");
    auto stale = second; stale.game_frame = first.game_frame;
    check(rejects(stale,true), "duplicate game frame cannot supply fresh held-eye movement");
    auto old = second; old.ticks = first.ticks + 200;
    check(rejects(old,true), "an old camera sample is not reused across a delayed view");
    auto missing_view = second; ++missing_view.sequence;
    check(rejects(missing_view,true), "a missed view cannot reuse an unrelated first camera");
    auto wrong_pair = second; ++wrong_pair.xr_time;
    check(rejects(wrong_pair,true), "different XR pair cannot validate held-eye movement");
    auto missing = second; missing.game_rotation_valid = missing.orbit_target_valid = false;
    check(rejects(missing,true), "missing camera and target preserve the existing fallback");
    auto changed = second; ++changed.game_camera; ++changed.orbit_target_id;
    check(rejects(changed,true), "switching camera and actor invalidates prior qualification");
    check(rejects(second,false), "a view without relocation leaves fallback in control");

    // 1st-person HMD-aiming: eye 0 carries the head turn in rotation while eye 1
    // drops it (pair_turn already realigns eye 1), and game_rotation catches up.
    {
        auto head_driven = seq;
        auto f = head_driven.sample(true, 0, 28, 0, 28, true, true);
        f.rotation[1] += 1.47;
        head_driven.held.observe(f, true, true, head_driven.slot);
        auto s = head_driven.sample(false, 0, 29.47, 0, 28, true, true);
        check(!head_driven.held.observe(s, false, true, head_driven.slot),
            "head-driven pair_turn must not be double-applied as a held-camera turn");
    }
    // Mid-turn duplicate slot-grid snap: slot_ == slot, but both sit > 0.6 deg
    // ahead of the rendered XR pose.
    {
        auto dup_slot = seq;
        auto f = dup_slot.sample(true, 0, 28, 0, 28, true, true);
        auto snapped = dup_slot.slot;
        snapped.orientation = {0, .01047178F, 0, .99994517F}; // 1.2 deg yaw
        dup_slot.held.observe(f, true, true, snapped);
        auto s = dup_slot.sample(false, 0, 29.3, 0, 28, true, true);
        check(!dup_slot.held.observe(s, false, true, snapped),
            "duplicate slot snap away from render pose cannot trigger held-camera turn");
    }
    // Head deceleration/reversal: the prior pair moved the head 1.0 deg in pitch
    // before stopping on this pair; lagged game_rotation must not fire.
    {
        auto decel = seq;
        auto f = decel.sample(true, 0, 28, 0, 28, true, true);
        f.xr_eyes[0].orientation = {.00872654F, 0, 0, .99996192F}; // 1.0 deg pitch
        auto stopped_slot = f.xr_eyes[0];
        decel.held.observe(f, true, true, stopped_slot);
        auto s = decel.sample(false, 1.0, 28, 0, 28, true, true);
        s.xr_eyes[0].orientation = f.xr_eyes[0].orientation;
        check(!decel.held.observe(s, false, true, stopped_slot),
            "prior-pair head motion cannot trigger held-camera turn after stopping");
    }
    // Casual horizontal head turn (0.5 deg yaw, 0 deg pitch) while the 3rd-person
    // camera is pitching vertically must keep pitch tracking without snapping to 0,
    // while still suppressing yaw (reproduces Hogwarts Legacy pid55920 88.578s).
    {
        OrbitSequence pitch_seq;
        for (int i = 0; i < 6; ++i) pitch_seq.pair(-2.0 * i, 4.0 * i, -1.0, 2.0, true, true);
        auto f = pitch_seq.sample(true, -12.0, 24.0, -12.0, 24.0, true, true);
        pitch_seq.held.observe(f, true, true, pitch_seq.slot);
        auto s = pitch_seq.sample(false, -13.5, 26.0, -12.0, 24.0, true, true);
        auto yawed_slot = pitch_seq.slot;
        yawed_slot.orientation = {0, .00436331F, 0, .99999048F}; // 0.50 deg pure yaw
        const auto c = pitch_seq.held.observe(s, false, true, yawed_slot, false);
        check(c && c->axes == 1u && near(c->pitch, -1.5, .06) && near(c->yaw, 0.0, 1e-6),
            "casual horizontal head turn must preserve vertical pitch tracking while suppressing yaw");
        // Decoupled Pitch ON must suppress pitch while keeping yaw when head is still.
        OrbitSequence dp_seq;
        for (int i = 0; i < 6; ++i) dp_seq.pair(-2.0 * i, 4.0 * i, -1.0, 2.0, true, true);
        auto df = dp_seq.sample(true, -12.0, 24.0, -12.0, 24.0, true, true);
        dp_seq.held.observe(df, true, true, dp_seq.slot, true);
        auto ds = dp_seq.sample(false, -13.5, 26.0, -12.0, 24.0, true, true);
        const auto dc = dp_seq.held.observe(ds, false, true, dp_seq.slot, true);
        check(dc && dc->axes == 2u && near(dc->pitch, 0.0, 1e-6) && near(dc->yaw, 2.0, .06),
            "Decoupled Pitch must suppress OSR held-camera pitch without breaking yaw");
    }
}


void held_mixed_axes_test() {
    OrbitSequence seq;
    auto pair = [&](double pitch, double yaw, double dp, double dy) {
        const auto first = seq.sample(true, pitch, yaw, pitch, yaw, true, true);
        seq.held.observe(first, true, true, seq.slot);
        auto second = seq.sample(false, pitch + dp, yaw + dy, pitch, yaw, true, true);
        // This camera manager exposes live yaw and pair-held pitch. The
        // independent shoulder-orbit sample is needed only for pitch.
        second.game_rotation[0] = pitch;
        return seq.held.observe(second, false, true, seq.slot);
    };
    for (int i = 0; i < 6; ++i) pair(2*i,4*i,1,2);
    const auto both = pair(12,24,-1,-2);
    check(both && both->source == 3 && both->axes == 3 &&
        near(both->pitch,-1,.06) && near(both->yaw,-2,.06),
        "independent axes use live yaw and orbit pitch in the same reversal");
}

using Travel = std::array<double, 3>;

xrfg::UevrEyeCamera next_draw(xrfg::UevrEyeCamera sample, Travel camera, Travel pawn,
    std::optional<bool> airborne = std::nullopt) {
    ++sample.game_frame;
    ++sample.sequence;
    sample.ticks += 11;
    sample.pawn_airborne = airborne;
    for (unsigned i = 0; i < camera.size(); ++i) {
        sample.base_location[i] += camera[i];
        sample.orbit_target[i] += pawn[i];
    }
    return sample;
}

void followed_jump_test() {
    OrbitSequence setup;
    const auto first = setup.sample(true, 0, 0, 0, 0, true, true);
    const auto pair = [&](const xrfg::UevrEyeCamera& before, const xrfg::UevrEyeCamera& after) {
        xrfg::UevrFollowedJump jump;
        check(!jump.observe(before), "a single camera cannot establish followed translation");
        return jump.observe(after);
    };
    const Travel level{15, -7, 0}, diagonal{16, 7, 6}, up{0, 0, 12}, down{0, 0, -12};
    auto airborne = first;
    airborne.pawn_airborne = true;
    check(pair(airborne, next_draw(airborne, level, level, true)),
        "a moving airborne pawn can travel horizontally with its camera");
    check(pair(airborne, next_draw(airborne, diagonal, diagonal, true)),
        "diagonal airborne motion qualifies even when the horizontal part is larger");
    auto ground = first;
    ground.pawn_airborne = false;
    check(!pair(ground, next_draw(ground, level, level, false)),
        "a grounded running pawn retains normal stereo history");
    check(pair(ground, next_draw(ground, up, up, false)),
        "the original predominantly vertical camera and pawn movement retains its accepted behavior");
    check(pair(ground, next_draw(ground, diagonal, diagonal, false)),
        "a custom movement mode can report IsFalling false during a measured diagonal lift");
    check(!pair(airborne, next_draw(airborne, diagonal, {}, true)),
        "a camera orbit around a stationary pawn cannot qualify");
    check(!pair(airborne, next_draw(airborne, level, {-15, 7, 0}, true)),
        "opposing pawn and camera translations do not count as a followed jump");
    check(!pair(airborne, next_draw(airborne, {}, {}, true)), "a stationary pair retains normal history");

    check(pair(first, next_draw(first, up, up)), "geometry alone retains a standing ascent");
    check(pair(first, next_draw(first, down, down)), "geometry alone retains a standing descent");
    xrfg::UevrFollowedJump arc;
    arc.observe(first);
    auto draw = next_draw(first, diagonal, diagonal);
    check(arc.observe(draw), "a fresh diagonal ascent works when the game omits airborne state");
    for (unsigned elapsed = 11; elapsed <= 165; elapsed += 11) {
        draw = next_draw(draw, level, level);
        check(arc.observe(draw) == (elapsed <= 150),
            "an unknown horizontal apex carries at most 150 ms from the last measured lift");
    }
    xrfg::UevrFollowedJump landed;
    landed.observe(first);
    draw = next_draw(first, diagonal, diagonal, true);
    check(landed.observe(draw), "an airborne lift primes the landing control");
    draw = next_draw(draw, level, level, false);
    check(!landed.observe(draw), "an explicit negative movement result cancels level carry immediately");
    draw = next_draw(draw, level, level);
    check(!landed.observe(draw), "a missing movement result after landing cannot resume the old jump");
    xrfg::UevrFollowedJump running;
    running.observe(first);
    draw = first;
    for (unsigned i = 0; i < 12; ++i) {
        draw = next_draw(draw, level, level);
        check(!running.observe(draw), "cold level travel without a movement receipt stays inactive");
    }

    const auto valid = next_draw(airborne, diagonal, diagonal, true);
    auto changed = valid;
    ++changed.game_frame;
    check(!pair(airborne, changed), "a skipped game viewport invalidates followed motion");
    changed = valid; ++changed.sequence;
    check(!pair(airborne, changed), "a skipped camera observation invalidates followed motion");
    changed = valid; changed.ticks += 500;
    check(!pair(airborne, changed), "a stale draw after a pause cannot qualify");
    changed = valid; ++changed.orbit_target_id;
    check(!pair(airborne, changed), "a replaced pawn cannot inherit its predecessor's jump");
    changed = valid; ++changed.game_camera;
    check(!pair(airborne, changed), "a replaced camera cannot inherit a jump");
    changed = valid; changed.world_to_meters *= 2;
    check(!pair(airborne, changed), "world-scale changes invalidate measured travel");
    changed = valid; changed.orbit_target_valid = false;
    check(!pair(airborne, changed), "a movement flag without a measured pawn position is insufficient");
    check(!pair(airborne, next_draw(airborne, {1800, 0, 230}, {1800, 0, 230}, true)),
        "a camera and pawn teleport cannot activate followed motion");
}

}

int main() {
    using namespace xrfg;
    held_orbit_test(true,false,0,3.0);
    held_orbit_test(false,true,0,-3.0);
    held_orbit_test(true,false,1.5,0);
    held_orbit_test(false,true,-1.5,0);
    held_orbit_rejections();
    held_mixed_axes_test();
    // FRotator axes: yaw 90 looks along +Y, right is -X; pitch 90 looks up.
    {
        std::array<double, 3> f{}, r{}, u{};
        uevr_rotator_axes({0, 0, 0}, f, r, u);
        check(near(f[0], 1) && near(r[1], 1) && near(u[2], 1), "identity rotator: X forward, Y right, Z up");
        uevr_rotator_axes({0, 90, 0}, f, r, u);
        check(near(f[1], 1) && near(r[0], -1) && near(u[2], 1), "yaw 90 looks along +Y");
        uevr_rotator_axes({90, 0, 0}, f, r, u);
        check(near(f[2], 1) && near(u[0], -1), "pitch 90 looks up");
    }
    // View-to-world: view z (forward) maps to the rotator's forward, positions
    // relative to the origin.
    {
        UevrEyeCamera camera{};
        camera.location = {1000100.0, 200.0, 50.0};
        camera.rotation = {0, 90, 0};
        const auto m = uevr_view_to_world(camera, {1000000.0, 0, 0});
        const auto p = transform(m, {0, 0, 10, 1});
        check(near(p[0], 100) && near(p[1], 210) && near(p[2], 50), "10 units ahead lands along +Y from the relative position");
        const auto inv = uevr_rigid_inverse(m);
        const auto back = transform(inv, p);
        check(near(back[2], 10) && near(back[0], 0) && near(back[1], 0), "rigid inverse returns to view space");
    }
    // Projection: the field's edges land on the clip edges; depth = near / z.
    {
        const float left = -0.9F, right = 0.7F, up = 0.8F, down = -0.85F, near_plane = 10.0F;
        const auto p = uevr_projection(left, right, up, down, near_plane);
        const float z = 250.0F;
        const auto at_right = transform(p, {std::tan(right) * z, 0, z, 1});
        check(near(at_right[0] / at_right[3], 1.0, 1e-4), "right edge at x = 1");
        const auto at_left = transform(p, {std::tan(left) * z, 0, z, 1});
        check(near(at_left[0] / at_left[3], -1.0, 1e-4), "left edge at x = -1");
        const auto at_up = transform(p, {0, std::tan(up) * z, z, 1});
        check(near(at_up[1] / at_up[3], 1.0, 1e-4), "top edge at y = 1");
        check(near(at_up[2] / at_up[3], near_plane / z, 1e-6), "reversed infinite depth");
        UevrMatrix inverse{};
        check(uevr_invert(p, inverse), "projection inverts");
    }
    // Image field from a submitted rectangle: Dead Island 2 under UEVR AFR
    // submits the right eye as x 508..4172 of a 4172-wide image.
    {
        const float l = -0.9F, r = 0.75F, u = 0.85F, d = -0.9F;
        const auto t = uevr_image_tangents(l, r, u, d, 508, 0, 3664, 3268, 4172, 3268);
        const float sx = (std::tan(r) - std::tan(l)) / 3664.0F;
        check(near(t.left, std::tan(l) - 508 * sx, 1e-5) && near(t.right, std::tan(r), 1e-4),
            "right eye: the image extends the field to the left");
        check(near(t.up, std::tan(u), 1e-6) && near(t.down, std::tan(d), 1e-5), "full height: vertical field unchanged");
        const auto whole = uevr_image_tangents(l, r, u, d, 0, 0, 4172, 3268, 4172, 3268);
        check(near(whole.left, std::tan(l)) && near(whole.right, std::tan(r), 1e-5), "whole image: the submitted field");
    }
    // Eye to eye: the right eye 64 mm to the right of the left one, same
    // orientation. A point in the right eye's view maps 64 mm (x100 units)
    // further right in the left eye's view; depth is kept.
    {
        UevrXrPose left{{0, 0, 0, 1}, {-0.032F, 1.6F, 0}};
        UevrXrPose right{{0, 0, 0, 1}, {0.032F, 1.6F, 0}};
        const auto m = uevr_eye_to_eye(left, right, 100.0F);
        const auto p = transform(m, {0, 0, 300, 1});
        check(near(p[0], 6.4, 1e-3) && near(p[1], 0) && near(p[2], 300, 1e-3), "right eye origin sits +6.4 units in the left view");
        // Head turned 90 degrees left (about +Y): the eye offset is still along view x.
        const float s = std::sqrt(0.5F);
        UevrXrPose l2{{0, s, 0, s}, {0, 1.6F, 0.032F}};
        UevrXrPose r2{{0, s, 0, s}, {0, 1.6F, -0.032F}};
        const auto m2 = uevr_eye_to_eye(l2, r2, 100.0F);
        const auto p2 = transform(m2, {0, 0, 0, 1});
        check(near(p2[0], 6.4, 1e-3) && near(p2[2], 0, 1e-3), "head orientation does not change the eye offset in view space");
        // A canted eye: rotation carries over with z flipped consistently.
        const float c = std::cos(0.1F), sn = std::sin(0.1F);
        UevrXrPose r3{{0, -sn, 0, c}, {0.032F, 1.6F, 0}};
        const auto m3 = uevr_eye_to_eye(left, r3, 100.0F);
        const auto forward = transform(m3, {0, 0, 1, 0});
        // OpenXR yaw -0.2 rad turns the right eye's forward (-z) to the right.
        check(forward[0] > 0.19F && forward[0] < 0.2F && forward[2] > 0.97F, "canted right eye looks right in UE view axes");
    }
    // Eye phase: the location UEVR adds differs between eyes by the IPD along
    // the view's right axis, whatever the player's own motion.
    {
        UevrEyePhase phase;
        std::optional<unsigned> eye;
        int correct = 0, known = 0;
        for (std::uint64_t i = 0; i < 40; ++i) {
            UevrEyeCamera camera{};
            camera.sequence = 1000 + i;
            const unsigned truth = static_cast<unsigned>((i + 1) & 1); // sequence 1000 is the right eye
            // Strafing right 8 units per frame (more than the IPD) and turning.
            const double base_y = 8.0 * double(i);
            camera.rotation = {0, 2.0 * double(i), 0};
            std::array<double, 3> f{}, r{}, u{};
            uevr_rotator_axes(camera.rotation, f, r, u);
            camera.base_location = {0, base_y, 170};
            const double head = 3.0;  // common head offset along forward
            const double side = truth == 1 ? 3.2 : -3.2; // the right eye sits to the right
            for (int k = 0; k < 3; ++k)
                camera.location[k] = camera.base_location[k] + f[k] * head + r[k] * side;
            eye = phase.observe(camera, 1.0F);
            if (eye) { ++known; correct += *eye == truth ? 1 : 0; }
        }
        check(known == 39 && correct == known, "every view after the first is told its physical eye while strafing and turning");
    }
    // Yaw about up: UE yaw turns X toward Y; the position stays.
    {
        UevrEyeCamera camera{};
        camera.location = {10, 20, 30};
        const auto m = uevr_view_to_world(camera, {0, 0, 0});
        const auto turned = uevr_yaw_about_up(m, 90.0);
        const auto fwd = transform(turned, {0, 0, 1, 0});
        const auto pos = transform(turned, {0, 0, 0, 1});
        check(near(fwd[0], 0, 1e-5) && near(fwd[1], 1, 1e-5) && near(pos[0], 10) && near(pos[1], 20), "yaw 90 turns forward from +X to +Y in place");
    }
    // Queue: a release takes the oldest view of its eye; a newer frame's view
    // stays for its own release.
    {
        UevrEyeCameraQueue queue;
        UevrEyeCamera a{}; a.sequence = 1; a.ticks = 100;
        UevrEyeCamera b{}; b.sequence = 2; b.ticks = 110;
        UevrEyeCamera c{}; c.sequence = 3; c.ticks = 120;
        queue.push(a, 0); queue.push(b, 1); queue.push(c, 0);
        auto first = queue.take_oldest(125, 100);
        check(first && first->camera.sequence == 1 && first->eye == 0, "oldest view first, with its eye");
        auto second = queue.take_oldest(125, 100);
        check(second && second->camera.sequence == 2 && second->eye == 1, "then the next frame's view");
        auto stale = queue.take_oldest(400, 100);
        check(!stale, "too old: a view that was never rendered is dropped");
        // A lost view: the queue holds the next frame's other eye. Taking by
        // eye leaves it for its own release instead of using it here.
        UevrEyeCameraQueue lost;
        UevrEyeCamera r1{}; r1.sequence = 11; r1.ticks = 100;
        UevrEyeCamera l2{}; l2.sequence = 12; l2.ticks = 110;
        lost.push(r1, 1);
        check(!lost.take_eye(0, 115, 100), "no left view queued: none taken");
        lost.push(l2, 0);
        auto back_right = lost.take_eye(1, 118, 100);
        check(back_right && back_right->camera.sequence == 11, "the right release still gets its view");
        auto back_left = lost.take_eye(0, 125, 100);
        check(back_left && back_left->camera.sequence == 12, "and the next left release its own: back in step");
    }
    // The first view can be mislabelled by head translation across pairs.
    // A pair sharing an XR pose resolves both labels before either release.
    {
        UevrEyePhase phase;
        UevrEyeCameraQueue queue;
        for (unsigned pair = 0; pair < 8; ++pair) {
            for (unsigned eye = 0; eye < 2; ++eye) {
                UevrEyeCamera camera{};
                camera.sequence = 2 * pair + eye + 1;
                camera.ticks = 100 + camera.sequence;
                camera.xr_valid = true;
                camera.xr_time = 1'000'000 + pair * 11'111'111;
                camera.world_to_meters = 100;
                camera.base_location = {1000.0 * pair, 100.0 * eye, 170};
                camera.rotation = {0, 3.0 * pair + eye * 2.0, 0};
                std::array<double, 3> forward{}, right{}, up{};
                uevr_rotator_axes(camera.rotation, forward, right, up);
                const double head_side = pair % 2 ? 12.0 : -12.0;
                const double side = head_side + (eye ? 3.2 : -3.2);
                for (unsigned k = 0; k < 3; ++k)
                    camera.location[k] = camera.base_location[k] + right[k] * side + forward[k] * 5.0;
                queue.push(camera, phase.observe(camera, 2.0F).value_or(2));
            }
            for (unsigned eye = 0; eye < 2; ++eye) {
                const auto selected = queue.take_eye(eye, 200, 200);
                check(selected && selected->eye == eye && selected->camera.sequence == 2 * pair + eye + 1,
                    "paired XR cameras retain exact source identity through head translation and engine turns");
            }
        }
        queue.clear();
        UevrEyeCamera left{}, right{};
        left.xr_valid = right.xr_valid = true;
        left.xr_time = right.xr_time = 900'000'000;
        left.world_to_meters = right.world_to_meters = 100;
        left.sequence = 100; right.sequence = 101; left.ticks = right.ticks = 200;
        left.location = {5, -11.4, 0};
        right.rotation = {0, 90, 0}; right.base_rotation = right.rotation;
        right.location = {5, 5, 0};
        queue.push(left, 0); queue.push(right, 2);
        const auto paired_left = queue.take_eye(0, 200, 200);
        const auto paired_right = queue.take_eye(1, 200, 200);
        check(paired_left && paired_left->camera.sequence == 100 && paired_right && paired_right->camera.sequence == 101,
            "a same-pose pair resolves an undecided view using each camera's own right axis");
        queue.clear();
        right.xr_time += 1;
        queue.push(left, 0); queue.push(right, 2);
        check(!queue.take_eye(1, 200, 200), "different XR samples cannot be relabelled as a stereo pair");
        queue.clear();
        right.xr_time = left.xr_time;
        right.xr_eyes[1].orientation = {0, 0.1F, 0, 0.994987F};
        queue.push(left, 0); queue.push(right, 2);
        check(!queue.take_eye(1, 200, 200), "canted views retain the existing eye classifier");
        queue.clear();
        UevrEyeCamera future{}; future.sequence = 200; future.ticks = 200;
        future.xr_valid = true; future.xr_time = 1'000'000'000;
        queue.push(future, 0);
        check(!queue.take_eye(0, 200, 200, 950'000'000) && queue.size() == 1,
            "a missing camera cannot borrow a future frame's view");
        const auto later = queue.take_eye(0, 200, 200, future.xr_time);
        check(later && later->camera.sequence == 200, "the future camera remains available for its own frame");
    }
    // Stick share of the engine's yaw step over a pair (r39 receipts).
    {
        check(near(uevr_stick_yaw_step(2.82, 0.03, 0.0), 2.82), "Dead Island 2: a stick turn keeps its whole step");
        check(near(uevr_stick_yaw_step(2.82, -0.8, -0.8), 2.82), "a head turn UEVR adds itself does not touch a stick step");
        check(near(uevr_stick_yaw_step(1.58, 1.60, 0.0), 0.0), "Atomic Heart: the engine carried the head's turn, no stick share");
        check(near(uevr_stick_yaw_step(-0.64, -0.62, 0.01), 0.0), "the same turning left");
        check(near(uevr_stick_yaw_step(3.0, 1.0, 0.0), 2.0), "stick and carried head together: the stick's part");
        check(near(uevr_stick_yaw_step(0.0, 1.5, 0.0), 0.0), "no engine step, no stick share");
    }
    // Turn between two cameras, applied to a third in place (Atomic Heart's
    // second frame of a pair, 1.03 deg behind its first).
    {
        UevrEyeCamera c{}; c.rotation = {10.0, -178.52, 2.0}; c.location = {50, 60, 70};
        const auto p = uevr_view_to_world(c, {0, 0, 0});
        const auto q = uevr_yaw_about_up(p, -1.03);
        const auto turn = uevr_turn_between(p, q);
        check(near(uevr_turn_degrees(turn), 1.03, 1e-3) && near(uevr_turn_yaw_degrees(turn), -1.03, 1e-3),
            "the turn between two cameras: its angle and its yaw");
        UevrEyeCamera d{}; d.rotation = {-5.0, 30.0, 0.0}; d.location = {1, 2, 3};
        const auto m = uevr_view_to_world(d, {0, 0, 0});
        const auto turned = uevr_turn_in_place(m, turn);
        const auto want = uevr_yaw_about_up(m, -1.03);
        bool same = true;
        for (int i = 0; i < 16; ++i) same = same && near(turned[i], want[i], 1e-4);
        check(same, "turned in place like a yaw about up, position kept");
        check(near(uevr_turn_degrees(uevr_turn_between(m, m)), 0.0, 0.05), "a camera onto itself: no turn");
    }
    // Outside-Draw CalculateStereoViewOffset filtering (Hogwarts Legacy gameplay
    // Tick calls CalculateStereoViewOffset outside UGameViewportClient::Draw).
    {
        check(uevr_accept_view_offset_call(false, false, 0), "unpaired draw hooks keep accepting view offsets");
        check(uevr_accept_view_offset_call(true, false, 0), "paired hooks before first Draw keep accepting view offsets");
        check(uevr_accept_view_offset_call(true, true, 1), "in-Draw view offset accepted");
        check(uevr_accept_view_offset_call(true, true, 2), "nested in-Draw view offset accepted");
        check(!uevr_accept_view_offset_call(true, true, 0), "outside-Draw view offset ignored once Draw is live");
        UevrEyePhase phase;
        UevrEyeCameraQueue queue;
        std::uint64_t seq = 0, last_seq = 0;
        for (unsigned pair = 0; pair < 6; ++pair) {
            for (unsigned eye = 0; eye < 2; ++eye) {
                // In-Draw real eye call.
                if (uevr_accept_view_offset_call(true, true, 1)) {
                    UevrEyeCamera camera{};
                    camera.sequence = ++seq;
                    camera.ticks = 100 + seq;
                    camera.xr_valid = true;
                    camera.xr_time = 2'000'000 + pair * 22'222'222;
                    camera.world_to_meters = 100;
                    camera.location = {0, eye ? 3.2 : -3.2, 0};
                    queue.push(camera, phase.observe(camera, 2.0F).value_or(2));
                }
                // Outside-Draw stray call repeating the previous eye.
                if (uevr_accept_view_offset_call(true, true, 0)) {
                    UevrEyeCamera stray{};
                    stray.sequence = ++seq;
                    stray.ticks = 100 + seq;
                    stray.xr_valid = true;
                    stray.xr_time = 2'000'000 + pair * 22'222'222;
                    stray.world_to_meters = 100;
                    stray.location = {0, eye ? 3.2 : -3.2, 0};
                    queue.push(stray, phase.observe(stray, 2.0F).value_or(2));
                }
            }
            for (unsigned eye = 0; eye < 2; ++eye) {
                const auto taken = queue.take_eye(eye, 200, 200);
                check(taken && taken->eye == eye && taken->camera.sequence == last_seq + 1,
                    "filtered outside-Draw queries keep camera.sequence contiguous (+1 per eye)");
                if (taken) last_seq = taken->camera.sequence;
            }
            check(queue.size() == 0, "no stray outside-Draw views accumulate in the camera queue");
        }
    }
    {
        // Regression: under Independent pacing, virtual WaitFrame predictions
        // omit queued FIFO depth (pending * period), so snapping without the
        // pending floor can collide with an already-queued packet's slot.
        constexpr std::int64_t P = 11'111'111;
        constexpr std::int64_t last = 186'098'404'199'000;
        // Phase A (77s log): pending=1, app 7.63ms ahead of last -> must snap to k=2, not k=1.
        const auto [s1, ok1] = uevr_snap_osr_slot_time(last + 7'626'200, last, P, 1, last + P, true);
        check(ok1 && s1 == last + 2 * P, "Independent snap respects pending=1 floor instead of colliding on k=1");
        // Phase B (98s log): pending=1, app 14.73ms ahead of last -> remains k=2.
        const auto [s2, ok2] = uevr_snap_osr_slot_time(last + 14'730'000, last, P, 1, last + P, true);
        check(ok2 && s2 == last + 2 * P, "Independent snap keeps k=2 when phase is already aligned");
        // Empty queue: pending=0 -> unchanged (k=1 when 7.63ms ahead).
        const auto [s3, ok3] = uevr_snap_osr_slot_time(last + 7'626'200, last, P, 0, last, true);
        check(ok3 && s3 == last + P, "Independent snap with empty queue uses k=1");
        // Non-Independent pacing: unchanged (uses app directly without pending floor).
        const auto [s4, ok4] = uevr_snap_osr_slot_time(last + 7'626'200, last, P, 1, last + P, false);
        check(ok4 && s4 == last + P, "Non-Independent snap behavior unchanged");
        // Previous packet delivered early at last with content_time = last + P:
        // next frame with pending=0 must advance past last_delivered_display_time.
        const auto [s5, ok5] = uevr_snap_osr_slot_time(last + 10'500'000, last, P, 0, last + P, true);
        check(ok5 && s5 == last + 2 * P, "Independent snap advances strictly past recent last_delivered_display_time");
        // After a 5778 idle cycle with pending=2 (seq 2465 in pid46528): snap must succeed, not fall back unsnapped.
        const auto [s6, ok6] = uevr_snap_osr_slot_time(last + 17'600'000, last, P, 2, last, true);
        check(ok6 && s6 == last + 3 * P, "Independent snap with pending=2 after idle snaps cleanly to k=3");
    }
    followed_jump_test();
    if (failures == 0) std::printf("uevr afr osr tests passed\n");
    return failures == 0 ? 0 : 1;
}
