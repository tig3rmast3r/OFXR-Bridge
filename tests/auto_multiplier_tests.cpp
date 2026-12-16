#include "xrfg/auto_multiplier.hpp"

#include <cstdio>
#include <cstdlib>

namespace {

int failures = 0;

void check(bool cond, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "FAIL: %s\n", msg);
        ++failures;
    }
}

constexpr std::int64_t k90Hz = 11'111'111LL; // 11.111 ms
constexpr std::int64_t kMs = 1'000'000LL;
constexpr std::int64_t kSec = 1'000'000'000LL;

struct Sim {
    xrfg::AutoMultiplierController ctrl;
    std::int64_t now{kSec};
    std::uint64_t delivered{100};
    std::uint64_t expired{};
    std::uint64_t starved{};
    std::uint64_t idle{};

    xrfg::AutoMultiplierDecision step(std::int64_t interval_ns, std::int64_t ofxr_wait_ns,
                                      std::uint64_t add_delivered, std::uint64_t add_idle,
                                      float gpu_pct, bool gpu_valid = true,
                                      float synth_ms = 2.0F, bool synth_valid = true,
                                      bool synth_tail_only = false, std::uint64_t add_starved = 0) {
        now += interval_ns;
        delivered += add_delivered;
        idle += add_idle;
        starved += add_starved;
        xrfg::AutoMultiplierSample s{};
        s.now_ns = now;
        s.physical_period_ns = k90Hz;
        s.frame_interval_ns = interval_ns;
        s.ofxr_wait_ns = ofxr_wait_ns;
        s.delivered = delivered;
        s.expired = expired;
        s.starved = starved;
        s.idle = idle;
        s.gpu_util_percent = gpu_pct;
        s.gpu_util_valid = gpu_valid;
        s.synth_gpu_ms = synth_ms;
        s.synth_gpu_valid = synth_valid;
        s.synth_gpu_tail_only = synth_tail_only;
        return ctrl.observe(s);
    }
};

void test_initial_multiplier() {
    xrfg::AutoMultiplierController c;
    c.configure({.enabled = true, .min_multiplier = 2, .max_multiplier = 4});
    check(c.current() == 2U, "starts at 2X when allow-1X is off");

    c.configure({.enabled = false, .min_multiplier = 2, .max_multiplier = 4});
    c.configure({.enabled = true, .min_multiplier = 1, .max_multiplier = 4});
    check(c.current() == 1U, "starts at 1X when allow-1X is on");
}

void test_gpu_bound_step_up_and_down() {
    Sim sim;
    sim.ctrl.configure({.enabled = true, .min_multiplier = 1, .max_multiplier = 4});
    check(sim.ctrl.current() == 1U, "gpu scenario starts at 1X");

    // Prime baseline.
    sim.step(k90Hz, 0, 1, 0, 99.F, true, 0.F, false);

    // GPU-bound at 1X: game runs ~55 FPS (18 ms) -> misses 90 Hz -> should step to 2X after startup grace + window.
    bool stepped_to_2 = false;
    for (int i = 0; i < 300; ++i) {
        const auto d = sim.step(18 * kMs, 0, 1, 1, 99.F, true, 0.F, false);
        if (d.changed && d.multiplier == 2U) {
            stepped_to_2 = true;
            break;
        }
    }
    check(stepped_to_2, "gpu-bound 1X steps up to 2X");
    check(sim.ctrl.current() == 2U, "now at 2X");

    // At 2X (22.22 ms budget): game takes 16 ms GPU + 2 ms synth + 1.6 ms comp = 19.6 ms (~88% GPU),
    // CPU takes 8 ms, sleeps 14.22 ms in OFXR pacing. Delivery locked 90 FPS (2 outputs per source).
    // Projected 1X GPU would be (19.6 - 2 - 0.8) / 11.11 = 151% >> 80% -> MUST NOT step down!
    for (int i = 0; i < 350; ++i) {
        const auto d = sim.step(2 * k90Hz, 14 * kMs, 2, 0, 88.F, true, 2.0F, true);
        check(!d.changed, "gpu-bound 2X stays at 2X even with fast CPU");
    }

    // Scene gets light: Game GPU = 6 ms, synth = 2 ms, comp = 1.6 ms -> total = 9.6 ms (43% GPU at 2X).
    // Projected 1X GPU = (9.6 - 2.0 - 0.8) / 11.11 = 61% <= 80%. CPU = 6 ms <= 8.89 ms (80% of 11.11).
    // Should step down to 1X after ~5 s.
    bool stepped_to_1 = false;
    for (int i = 0; i < 300; ++i) {
        const auto d = sim.step(2 * k90Hz, 16 * kMs, 2, 0, 43.F, true, 2.0F, true);
        if (d.changed && d.multiplier == 1U) {
            stepped_to_1 = true;
            break;
        }
    }
    check(stepped_to_1, "light scene at 2X steps down to 1X using synth-adjusted GPU headroom");
}

void test_cpu_bound_blocks_step_down() {
    Sim sim;
    sim.ctrl.configure({.enabled = true, .min_multiplier = 2, .max_multiplier = 4});
    sim.step(2 * k90Hz, 0, 2, 0, 45.F);

    // CPU-bound at 28 ms per frame (35 FPS) while GPU is only 45%.
    // Must step UP from 2X -> 3X!
    bool stepped_to_3 = false;
    for (int i = 0; i < 200; ++i) {
        const auto d = sim.step(28 * kMs, 0, 2, 1, 45.F);
        if (d.changed && d.multiplier == 3U) {
            stepped_to_3 = true;
            break;
        }
    }
    check(stepped_to_3, "cpu-bound 2X steps up to 3X despite 45% GPU");

    // Now at 3X (33.33 ms): CPU takes 26 ms, sleeps 7.33 ms in OFXR pacing. GPU is only 40%!
    // GPU headroom looks huge, BUT CPU (26 ms) > 0.80 * 22.22 ms = 17.78 ms -> MUST STAY AT 3X!
    for (int i = 0; i < 300; ++i) {
        const auto d = sim.step(3 * k90Hz, 7 * kMs, 3, 0, 40.F);
        check(!d.changed, "cpu-bound 3X does not step down when GPU is idle");
    }
}

void test_loading_hitch_ignored() {
    Sim sim;
    sim.ctrl.configure({.enabled = true, .min_multiplier = 2, .max_multiplier = 4});
    sim.step(2 * k90Hz, 10 * kMs, 2, 0, 65.F);

    // Steady 2X for 2 s.
    for (int i = 0; i < 90; ++i) {
        check(!sim.step(2 * k90Hz, 10 * kMs, 2, 0, 65.F).changed, "steady 2X before hitch");
    }
    // 250 ms shader/loading freeze (> 4 * 2P).
    check(!sim.step(250 * kMs, 0, 1, 5, 100.F).changed, "loading hitch ignored");
    // Resume steady 2X.
    for (int i = 0; i < 90; ++i) {
        check(!sim.step(2 * k90Hz, 10 * kMs, 2, 0, 65.F).changed, "steady 2X after hitch");
    }
    check(sim.ctrl.current() == 2U, "remained at 2X across loading hitch");
}

void test_bounce_backoff() {
    Sim sim;
    sim.ctrl.configure({.enabled = true, .min_multiplier = 2, .max_multiplier = 4});
    sim.step(2 * k90Hz, 0, 2, 0, 99.F);

    // Step up to 3X.
    for (int i = 0; i < 200 && sim.ctrl.current() == 2U; ++i) {
        sim.step(28 * kMs, 0, 2, 1, 99.F);
    }
    check(sim.ctrl.current() == 3U, "bounce test reached 3X");
    check(sim.ctrl.boundary_backoff_ns(2U) == 2'500'000'000LL, "initial 2X/3X backoff is 2.5 s");

    // Wait out cooldown and trigger a step-down to 2X (~3.25 s total).
    for (int i = 0; i < 200 && sim.ctrl.current() == 3U; ++i) {
        sim.step(3 * k90Hz, 22 * kMs, 3, 0, 40.F, true, 3.0F, true);
    }
    check(sim.ctrl.current() == 2U, "bounce test stepped down to 2X");

    // Immediately choke at 2X -> bounces back to 3X within bounce_window_ns (4.5 s).
    for (int i = 0; i < 150 && sim.ctrl.current() == 2U; ++i) {
        sim.step(28 * kMs, 0, 2, 1, 99.F);
    }
    check(sim.ctrl.current() == 3U, "bounce test stepped back up to 3X");
    check(sim.ctrl.boundary_backoff_ns(2U) == 5 * kSec, "backoff doubled to 5 s after bounce");
}

void test_external_fps_cap_no_flapping() {
    Sim sim;
    sim.ctrl.configure({.enabled = true, .min_multiplier = 1, .max_multiplier = 4});
    sim.step(k90Hz, 0, 1, 0, 40.F);

    // External 45 FPS cap -> game sleeps inside itself (ofxr_wait = 0, interval = 22.22 ms).
    // At 1X it only delivers 45 FPS -> steps up to 2X.
    for (int i = 0; i < 250 && sim.ctrl.current() == 1U; ++i) {
        sim.step(2 * k90Hz, 0, 1, 1, 40.F, true, 0.F, false);
    }
    check(sim.ctrl.current() == 2U, "external 45 FPS cap steps up from 1X to 2X");

    // At 2X: interval = 22.22 ms, ofxr_wait ≈ 0 ms (game's own cap held it), GPU = 40%.
    // Because active time = 22.22 ms > 0.80 * 11.11 ms, it MUST NOT step back down to 1X!
    for (int i = 0; i < 350; ++i) {
        const auto d = sim.step(2 * k90Hz, 0, 2, 0, 40.F, true, 2.0F, true);
        check(!d.changed, "external 45 FPS cap stays at 2X without flapping");
    }
}

void test_pdh_unavailable_fallback() {
    Sim sim;
    sim.ctrl.configure({.enabled = true, .min_multiplier = 2, .max_multiplier = 4});
    sim.step(2 * k90Hz, 0, 2, 0, 0.F, false);

    // Step up to 3X via delivery/CPU deficit with PDH unavailable.
    for (int i = 0; i < 200 && sim.ctrl.current() == 2U; ++i) {
        sim.step(28 * kMs, 0, 2, 1, 0.F, false);
    }
    check(sim.ctrl.current() == 3U, "no-PDH steps up to 3X");

    // Very light CPU (10 ms <= 0.72 * 22.22 ms = 16 ms) & clean delivery:
    // After startup PDH grace (5 s) + hold window (5 s), should still step down to 2X.
    bool stepped_down = false;
    for (int i = 0; i < 400; ++i) {
        const auto d = sim.step(3 * k90Hz, 23 * kMs, 3, 0, 0.F, false);
        if (d.changed && d.multiplier == 2U) {
            stepped_down = true;
            break;
        }
    }
    check(stepped_down, "no-PDH fallback still steps down when CPU + delivery have large headroom");
}

void test_msfs_4x_to_3x_to_2x_step_down() {
    Sim sim;
    sim.ctrl.configure({.enabled = true, .min_multiplier = 2, .max_multiplier = 4});
    sim.step(2 * k90Hz, 0, 2, 0, 90.F, true, 2.2F, true, true);

    // Step 2X -> 3X under heavy load (learns 2X streamed tail ~2.2 ms).
    for (int i = 0; i < 200 && sim.ctrl.current() == 2U; ++i) {
        sim.step(29 * kMs, 0, 2, 1, 92.F, true, 2.2F, true, true);
    }
    check(sim.ctrl.current() == 3U, "MSFS scenario stepped 2X -> 3X");

    // Step 3X -> 4X under heavier load (learns 3X streamed tail ~6.1 ms).
    for (int i = 0; i < 120 && sim.ctrl.current() == 3U; ++i) {
        sim.step(40 * kMs, 0, 3, 1, 99.F, true, 6.1F, true, true);
    }
    check(sim.ctrl.current() == 4U, "MSFS scenario stepped 3X -> 4X");

    // Heavy trees at 4X (99.8% GPU): MUST NOT falsely project low GPU from 3X tail-only reading!
    for (int i = 0; i < 160; ++i) {
        const auto d = sim.step(4 * k90Hz, 31 * kMs, 4, 0, 99.5F, true, 14.8F, true, false);
        check(!d.changed, "heavy 4X does not subtract 3X tail from 4X full batch");
    }

    // Easy scene at 4X (44.44 ms cycle): CPU active ~13.5 ms (wait ~30.9 ms),
    // GPU ~71% (31.6 ms busy), full 4X synth = 14.8 ms (estimated 4->3 savings = 4.0 ms).
    // Projected 3X GPU = (31.6 - 4.0 - 0.8) / 33.33 = 80.4% <= 86% -> MUST step 4X -> 3X!
    bool stepped_to_3 = false;
    for (int i = 0; i < 250; ++i) {
        const bool gpu_valid = (i % 17) != 0; // simulate occasional try_to_lock miss
        const auto d = sim.step(4 * k90Hz, 31 * kMs, 4, 0, 71.F, gpu_valid, 14.8F, true, false);
        if (d.changed && d.multiplier == 3U) {
            stepped_to_3 = true;
            break;
        }
    }
    check(stepped_to_3, "MSFS easy scene at 4X steps down to 3X");

    // Easy scene at 3X (33.33 ms cycle): CPU active ~13.5 ms (wait ~19.8 ms),
    // GPU ~71% (23.7 ms busy), streamed tails 6.1 ms vs 2.2 ms (savings = 3.9 ms),
    // EVEN WITH continuous `starved` waits on on-time 90 Hz frames!
    // Projected 2X GPU = (23.7 - 3.9 - 0.8) / 22.22 = 85.5% <= 86% -> MUST step 3X -> 2X!
    bool stepped_to_2 = false;
    for (int i = 0; i < 300; ++i) {
        const auto d = sim.step(3 * k90Hz, 20 * kMs, 3, 0, 71.F, true, 6.1F, true, true, 1);
        if (d.changed && d.multiplier == 2U) {
            stepped_to_2 = true;
            break;
        }
    }
    check(stepped_to_2, "MSFS easy scene at 3X steps down to 2X despite starved waits");
}

void test_starved_and_startup_do_not_falsely_escalate() {
    Sim sim;
    sim.ctrl.configure({.enabled = true, .min_multiplier = 2, .max_multiplier = 4});
    sim.step(2 * k90Hz, 0, 1, 1, 93.F, true, 0.F, false);

    // First 2.0 s: VR session ramp-up with missed frames -> startup grace MUST hold 2X!
    for (int i = 0; i < 80; ++i) {
        const auto d = sim.step(22 * kMs, 0, 1, 1, 93.F, true, 0.F, false);
        check(!d.changed, "startup grace suppresses false 2X -> 3X during VR warmup");
    }

    // Then steady locked 90 Hz at 2X with frequent `starved` readiness waits (>= 2 ms):
    // MUST stay locked at 2X indefinitely!
    for (int i = 0; i < 300; ++i) {
        const auto d = sim.step(2 * k90Hz, 6 * kMs, 2, 0, 82.F, true, 2.2F, true, true, 2);
        check(!d.changed, "locked 90 Hz at 2X with starved waits never escalates to 3X");
    }
}

void test_extrapolated_synth_savings_when_cur_unmeasured() {
    Sim sim;
    sim.ctrl.configure({.enabled = true, .min_multiplier = 2, .max_multiplier = 4});
    sim.step(2 * k90Hz, 0, 2, 0, 90.F, true, 6.6F, true);
    for (int i = 0; i < 200 && sim.ctrl.current() == 2U; ++i)
        sim.step(29 * kMs, 0, 2, 1, 92.F, true, 6.6F, true);
    for (int i = 0; i < 120 && sim.ctrl.current() == 3U; ++i)
        sim.step(40 * kMs, 0, 3, 1, 99.F, true, 10.6F, true);
    check(sim.ctrl.current() == 4U, "extrapolation test reached 4X");

    // No 4X synth sample arrives (synth_valid=false), GPU=72%:
    // extrapolated savings = 10.6 * 0.35 = 3.71 ms -> projected 3X = (32.0 - 3.71 - 0.8) / 33.33 = 82.5% <= 86%.
    bool stepped_to_3 = false;
    for (int i = 0; i < 250; ++i) {
        const auto d = sim.step(4 * k90Hz, 31 * kMs, 4, 0, 72.F, true, 0.F, false);
        if (d.changed && d.multiplier == 3U) {
            stepped_to_3 = true;
            break;
        }
    }
    check(stepped_to_3, "unmeasured 4X extrapolates synth savings from 3X and steps down");
}

void test_pid59836_overlapped_tail_and_pdh_jitter_3x_to_2x() {
    Sim sim;
    sim.ctrl.configure({.enabled = true, .min_multiplier = 2, .max_multiplier = 4});
    // 2X only sees streamed tails (~2.3 ms), never an uncontended full-batch reading.
    sim.step(2 * k90Hz, 0, 2, 0, 94.F, true, 2.3F, true, true);
    for (int i = 0; i < 200 && sim.ctrl.current() == 2U; ++i)
        sim.step(29 * kMs, 0, 2, 1, 100.F, true, 2.3F, true, true);
    check(sim.ctrl.current() == 3U, "pid59836 stepped 2X -> 3X");
    for (int i = 0; i < 120 && sim.ctrl.current() == 3U; ++i)
        sim.step(40 * kMs, 0, 3, 1, 100.F, true, 4.1F, true, true);
    check(sim.ctrl.current() == 4U, "pid59836 stepped 3X -> 4X");

    // 4X eases to 74% with full-batch 15.0 ms -> steps 4X -> 3X.
    for (int i = 0; i < 250 && sim.ctrl.current() == 4U; ++i)
        sim.step(4 * k90Hz, 29 * kMs, 4, 0, 74.F, true, 15.0F, true, false);
    check(sim.ctrl.current() == 3U, "pid59836 stepped 4X -> 3X");

    // 3X easy scene: GPU fluctuates 75.5% with occasional 79.5% 500ms PDH jitter,
    // full-batch 3X synth = 10.4 ms, overlapped 3X tail = 4.0 ms (2X full still unmeasured!).
    // Must prefer 10.4 ms full-batch savings (~4.68 ms) over 4.0-2.3=1.7 ms tail diff
    // AND smooth brief PDH jitter so 3X steps cleanly down to 2X!
    bool stepped_to_2 = false;
    for (int i = 0; i < 300; ++i) {
        const float gpu = ((i / 15) % 6 == 4) ? 79.5F : 75.5F;
        const bool send_full = (i == 10);
        const auto d = sim.step(3 * k90Hz, 18 * kMs, 3, 0, gpu, true,
            send_full ? 10.4F : 4.0F, true, !send_full);
        if (d.changed && d.multiplier == 2U) {
            stepped_to_2 = true;
            break;
        }
    }
    check(stepped_to_2, "pid59836 3X easy scene steps down to 2X despite overlapped tails and PDH jitter");
}

void test_pid55804_78pct_3x_steps_down_to_2x_and_bounce_tightens() {
    Sim sim;
    sim.ctrl.configure({.enabled = true, .min_multiplier = 2, .max_multiplier = 4});
    sim.step(2 * k90Hz, 0, 2, 0, 96.F, true, 2.2F, true, true);
    for (int i = 0; i < 200 && sim.ctrl.current() == 2U; ++i)
        sim.step(29 * kMs, 0, 2, 1, 100.F, true, 2.2F, true, true);
    for (int i = 0; i < 120 && sim.ctrl.current() == 3U; ++i)
        sim.step(40 * kMs, 0, 3, 1, 100.F, true, 6.8F, true, true);
    check(sim.ctrl.current() == 4U, "pid55804 reached 4X");

    // 4X eases to 77% (14.9 ms full synth) -> steps 4X -> 3X.
    for (int i = 0; i < 250 && sim.ctrl.current() == 4U; ++i)
        sim.step(4 * k90Hz, 28 * kMs, 4, 0, 77.F, true, 14.9F, true, false);
    check(sim.ctrl.current() == 3U, "pid55804 stepped 4X -> 3X");

    // 3X at 78.5% GPU (only overlapped 3.9 ms tail; uses 4X full synth * 0.34 = 5.07 ms):
    // proj_lo = (26.16 - 5.07 - 0.80) / 22.22 = 91.3% <= 95% -> MUST step 3X -> 2X!
    bool stepped_to_2 = false;
    for (int i = 0; i < 250; ++i) {
        const auto d = sim.step(3 * k90Hz, 18 * kMs, 3, 0, 78.5F, true, 3.9F, true, true);
        if (d.changed && d.multiplier == 2U) {
            stepped_to_2 = true;
            break;
        }
    }
    check(stepped_to_2, "pid55804 78.5% 3X steps down cleanly to 2X");

    // If that 2X immediately bounces back up to 3X, boundary_gpu_ratio_[2] tightens below 91.3%!
    for (int i = 0; i < 150 && sim.ctrl.current() == 2U; ++i)
        sim.step(29 * kMs, 0, 2, 1, 100.F, true, 2.2F, true, true);
    check(sim.ctrl.current() == 3U, "bounce returns to 3X");
    const float tightened = sim.ctrl.boundary_gpu_ratio(2U);
    check(tightened < 0.89F, "bounce tightens 3X->2X GPU threshold to prevent flapping");

    // A subsequent clean step-down that holds past bounce_window_ns (8 s) recovers the threshold.
    for (int i = 0; i < 300 && sim.ctrl.current() == 3U; ++i)
        sim.step(3 * k90Hz, 18 * kMs, 3, 0, 68.F, true, 3.9F, true, true);
    check(sim.ctrl.current() == 2U, "clean scene steps down after bounce");
    for (int i = 0; i < 420; ++i) // ~9.3 s stable at 2X
        sim.step(2 * k90Hz, 6 * kMs, 2, 0, 90.F, true, 2.2F, true, true);
    check(sim.ctrl.boundary_gpu_ratio(2U) > tightened, "clean hold past bounce window recovers GPU ceiling");

    // Changing max_multiplier resets any residual bounce backoff/tightening cleanly.
    sim.ctrl.configure({.enabled = true, .min_multiplier = 2, .max_multiplier = 3});
    check(sim.ctrl.boundary_gpu_ratio(2U) >= 0.949F, "changing max_multiplier resets boundary GPU ceiling");
}

void test_poisoned_lower_synth_does_not_delay_step_down() {
    Sim sim;
    sim.ctrl.configure({.enabled = true, .min_multiplier = 2, .max_multiplier = 4});
    sim.step(2 * k90Hz, 0, 2, 0, 96.F, true, 2.2F, true, true);
    for (int i = 0; i < 200 && sim.ctrl.current() == 2U; ++i)
        sim.step(29 * kMs, 0, 2, 1, 100.F, true, 2.2F, true, true);
    // Inject a single contended outlier (15.0 ms) into 3X full-batch before stepping to 4X.
    sim.step(40 * kMs, 0, 3, 1, 100.F, true, 15.0F, true, false);
    for (int i = 0; i < 120 && sim.ctrl.current() == 3U; ++i)
        sim.step(40 * kMs, 0, 3, 1, 100.F, true, 6.0F, true, true);
    check(sim.ctrl.current() == 4U, "poisoned-synth test reached 4X");

    // 4X eases to 76% GPU with 14.9 ms full synth: must ignore poisoned 15.0 ms 3X sample
    // and step 4X -> 3X within ~5 s (not stuck waiting for 68% GPU!).
    bool stepped_to_3 = false;
    for (int i = 0; i < 140; ++i) {
        const auto d = sim.step(4 * k90Hz, 28 * kMs, 4, 0, 76.F, true, 14.9F, true, false);
        if (d.changed && d.multiplier == 3U) {
            stepped_to_3 = true;
            break;
        }
    }
    check(stepped_to_3, "poisoned 15 ms 3X synth outlier does not delay 4X -> 3X step-down");
}

void test_pid3024_contended_2x_full_sample_does_not_stick_3x() {
    Sim sim;
    sim.ctrl.configure({.enabled = true, .min_multiplier = 2, .max_multiplier = 3});
    // 2X picks up a contended 6.77 ms full-batch wall-clock sample before escalating.
    sim.step(2 * k90Hz, 0, 2, 0, 94.F, true, 6.77F, true, false);
    for (int i = 0; i < 200 && sim.ctrl.current() == 2U; ++i)
        sim.step(29 * kMs, 0, 2, 1, 100.F, true, 2.3F, true, true);
    check(sim.ctrl.current() == 3U, "pid3024 stepped 2X -> 3X");

    // 3X picks up 9.48 ms full-batch sample (6.77 >= 0.65 * 9.48 -> must NOT use 9.48-6.77=2.71 ms!).
    // At 77% GPU in 3X, must step cleanly back to 2X!
    bool stepped_to_2 = false;
    for (int i = 0; i < 220; ++i) {
        const bool send_full = (i == 10);
        const auto d = sim.step(3 * k90Hz, 18 * kMs, 3, 0, 77.0F, true,
            send_full ? 9.48F : 3.9F, true, !send_full);
        if (d.changed && d.multiplier == 2U) {
            stepped_to_2 = true;
            break;
        }
    }
    check(stepped_to_2, "pid3024 77% 3X steps back to 2X despite contended 6.77 ms 2X sample");
}

void test_3x_pdh_wobble_pauses_instead_of_resetting() {
    Sim sim;
    sim.ctrl.configure({.enabled = true, .min_multiplier = 2, .max_multiplier = 4});
    sim.step(2 * k90Hz, 0, 2, 0, 95.F, true, 2.2F, true, true);
    for (int i = 0; i < 200 && sim.ctrl.current() == 2U; ++i)
        sim.step(29 * kMs, 0, 2, 1, 100.F, true, 2.2F, true, true);
    check(sim.ctrl.current() == 3U, "wobble test reached 3X");

    // Simulate 3X hovering near the 95% projected ceiling with a single 500 ms PDH wobble
    // every 2 s (15 frames = 0.5 s at 30 FPS): should step 3X -> 2X in ~4-5 s, not 30 s!
    bool stepped_to_2 = false;
    for (int i = 0; i < 180; ++i) { // 6.0 s total
        const bool wobble = (i >= 60 && i < 75); // one 500 ms upward wobble mid-hold
        const float gpu = wobble ? 83.0F : 79.0F;
        const auto d = sim.step(3 * k90Hz, 18 * kMs, 3, 0, gpu, true, 4.0F, true, true);
        if (d.changed && d.multiplier == 2U) {
            stepped_to_2 = true;
            break;
        }
    }
    check(stepped_to_2, "single 500 ms PDH wobble pauses hold instead of resetting 3X->2X for 30 s");
}

void test_5x_and_6x_step_up_and_down() {
    Sim sim;
    sim.ctrl.configure({.enabled = true, .min_multiplier = 2, .max_multiplier = 6});
    sim.step(2 * k90Hz, 0, 2, 0, 95.F, true, 5.0F, true);
    // Escalate 2X -> 3X -> 4X -> 5X -> 6X under heavy load.
    for (int i = 0; i < 200 && sim.ctrl.current() == 2U; ++i)
        sim.step(28 * kMs, 0, 2, 1, 99.F, true, 5.0F, true);
    check(sim.ctrl.current() == 3U, "5X/6X test stepped 2X -> 3X");
    for (int i = 0; i < 120 && sim.ctrl.current() == 3U; ++i)
        sim.step(40 * kMs, 0, 3, 1, 99.F, true, 8.0F, true);
    check(sim.ctrl.current() == 4U, "5X/6X test stepped 3X -> 4X");
    for (int i = 0; i < 120 && sim.ctrl.current() == 4U; ++i)
        sim.step(52 * kMs, 0, 4, 1, 99.F, true, 11.0F, true);
    check(sim.ctrl.current() == 5U, "5X/6X test stepped 4X -> 5X");
    for (int i = 0; i < 120 && sim.ctrl.current() == 5U; ++i)
        sim.step(64 * kMs, 0, 5, 1, 99.F, true, 14.0F, true);
    check(sim.ctrl.current() == 6U, "5X/6X test stepped 5X -> 6X");
    // Stay clamped at 6X even if load remains above 6X budget.
    for (int i = 0; i < 60; ++i) {
        const auto d = sim.step(75 * kMs, 0, 6, 1, 99.F, true, 17.0F, true);
        check(d.multiplier == 6U, "Auto stays clamped at max 6X");
    }
    // Headroom returns at 6X -> steps down 6X -> 5X -> 4X.
    bool stepped_to_5 = false;
    for (int i = 0; i < 200; ++i) {
        const auto d = sim.step(6 * k90Hz, 40 * kMs, 6, 0, 65.F, true, 17.0F, true);
        if (d.changed && d.multiplier == 5U) { stepped_to_5 = true; break; }
    }
    check(stepped_to_5, "Auto steps down 6X -> 5X when headroom returns");
    bool stepped_to_4 = false;
    for (int i = 0; i < 200; ++i) {
        const auto d = sim.step(5 * k90Hz, 32 * kMs, 5, 0, 60.F, true, 14.0F, true);
        if (d.changed && d.multiplier == 4U) { stepped_to_4 = true; break; }
    }
    check(stepped_to_4, "Auto steps down 5X -> 4X when headroom returns");
}

} // namespace

int main() {
    test_initial_multiplier();
    test_gpu_bound_step_up_and_down();
    test_cpu_bound_blocks_step_down();
    test_loading_hitch_ignored();
    test_bounce_backoff();
    test_external_fps_cap_no_flapping();
    test_pdh_unavailable_fallback();
    test_msfs_4x_to_3x_to_2x_step_down();
    test_starved_and_startup_do_not_falsely_escalate();
    test_extrapolated_synth_savings_when_cur_unmeasured();
    test_pid59836_overlapped_tail_and_pdh_jitter_3x_to_2x();
    test_pid55804_78pct_3x_steps_down_to_2x_and_bounce_tightens();
    test_poisoned_lower_synth_does_not_delay_step_down();
    test_pid3024_contended_2x_full_sample_does_not_stick_3x();
    test_3x_pdh_wobble_pauses_instead_of_resetting();
    test_5x_and_6x_step_up_and_down();
    if (failures == 0) {
        std::printf("auto_multiplier_tests: ALL PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "auto_multiplier_tests: %d FAILED\n", failures);
    return 1;
}
