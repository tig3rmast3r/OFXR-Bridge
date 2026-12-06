// UEVR Alternate Framewarp (VR_RenderingMethod=3) refreshes each eye's DLSS
// guides every other frame. DI2 + Hybrid 2X (v1254) alternated "Frame
// mismatch" (predecessor mismatch, code 16) with game-vector pairs on every
// other pair. The cadence latch must engage on that pattern, ignore isolated
// hitches, and release once guides are fresh again.
#include "xrfg/half_rate_guide_cadence.hpp"

#include <cstdio>

namespace {

int failures = 0;
void check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++failures;
    }
}

using Change = xrfg::HalfRateGuideCadence::Change;

void afw_cadence_latches_and_releases() {
    xrfg::HalfRateGuideCadence cadence;
    int entered_at = -1;
    for (int pair = 0; pair < 16; ++pair) {
        const bool reused = (pair & 1) != 0; // fresh, reused, fresh, reused...
        if (cadence.observe(reused) == Change::entered) entered_at = pair;
    }
    check(entered_at >= 0 && entered_at <= 8, "alternating reuse latches within the first window");
    check(cadence.latched(), "stays latched while the cadence continues");

    int left_at = -1;
    for (int pair = 0; pair < 32; ++pair)
        if (cadence.observe(false) == Change::left) left_at = pair;
    check(left_at == 15, "releases after sixteen consecutive fresh pairs");
    check(!cadence.latched(), "released");
}

void isolated_hitches_do_not_latch() {
    xrfg::HalfRateGuideCadence cadence;
    for (int pair = 0; pair < 200; ++pair) {
        const bool reused = pair % 10 == 0; // a dropped DLSS evaluation now and then
        check(cadence.observe(reused) == Change::none, "isolated reuse never latches");
    }
    check(!cadence.latched(), "native stereo stays on game vectors");
}

void fresh_pairs_inside_afw_keep_latch() {
    xrfg::HalfRateGuideCadence cadence;
    for (int pair = 0; pair < 16; ++pair) cadence.observe((pair & 1) != 0);
    // A short run of fresh pairs (e.g. a menu frame) must not flip back.
    for (int pair = 0; pair < 6; ++pair) cadence.observe(false);
    check(cadence.latched(), "short fresh run inside the AFW cadence keeps the latch");
}

} // namespace

int main() {
    afw_cadence_latches_and_releases();
    isolated_hitches_do_not_latch();
    fresh_pairs_inside_afw_keep_latch();
    if (failures == 0) std::puts("half_rate_guide_cadence_tests: PASS");
    return failures == 0 ? 0 : 1;
}
