#pragma once
#include "xrfg/autonomous_control.hpp"
#include "xrfg/rife_resolution.hpp"
#include <algorithm>
#include <vector>
#include <string>
#include <cmath>
#include <limits>
#include <optional>
#include <tuple>

namespace xrfg::autonomous {
inline constexpr std::uint64_t kBenchmarkSettleMs = 2500;
inline constexpr std::uint64_t kBenchmarkMeasureMs = 7500;
inline constexpr std::uint64_t kBenchmarkDurationMs = kBenchmarkSettleMs + kBenchmarkMeasureMs;
inline constexpr std::uint64_t kBenchmarkMemoryRequestMs = 8500;
inline constexpr std::uint64_t kBenchmarkFailFastMs = 2000;

inline constexpr std::uint64_t benchmark_measure_ms(bool = true) noexcept { return kBenchmarkMeasureMs; }
inline constexpr std::uint64_t benchmark_duration_ms(bool = true) noexcept { return kBenchmarkDurationMs; }
inline constexpr std::uint64_t benchmark_memory_request_ms(bool = true) noexcept { return kBenchmarkMemoryRequestMs; }

// A missing frame heartbeat is not proof that the game process exited.
// RIFE cold startup has a 60s worker handshake; other route rebuilds get 30s.
inline bool benchmark_reconfiguration_grace(const RuntimeStatus& runtime,
    std::uint64_t now, bool rife) noexcept {
    return runtime.process_id && runtime.sessions && runtime.heartbeat_ms &&
        now >= runtime.heartbeat_ms && now - runtime.heartbeat_ms < (rife ? 65000ULL : 30000ULL);
}

struct BenchmarkStep {
    int generation{}, backend{};
    bool disabled{};
    std::string label;
    int afw{};                 // 0 = off, 3 = OSR combined
    int multiplier{2};         // 2, 3, or 4
    int rife_quality{18};
    int osr{-1}, osr_lower_quality{-1}; // osr==2 when OSR active; osr_lower_quality 0=Normal, 1=Faster
    int aer{};                 // 1 = AER Frame Gen active, 0 = Stereo or OSR
};

// Unsupported NVIDIA routes are omitted rather than benchmarked as a fallback.
inline void filter_radeon_benchmark_plan(std::vector<BenchmarkStep>& plan, unsigned vendor) {
    if (vendor != 0x1002) return;
    std::erase_if(plan, [](const BenchmarkStep& step) {
        return !step.disabled &&
            (step.generation == 2 || ((step.generation == 0 || step.generation == 3) && step.backend != 0));
    });
}

inline const char* benchmark_rife_quality_label(int quality) {
    return quality == 25 ? "Very High" : xrfg::kRifeQualityNames[xrfg::rife_resolution_index(quality)];
}

inline BenchmarkOptions benchmark_preset_optical(bool aer, bool stop_at_refresh = false) noexcept {
    BenchmarkOptions opts{};
    opts.mode = aer ? BenchmarkMode::aer : BenchmarkMode::stereo;
    opts.include_optical = true;
    opts.include_rife = true;
    opts.include_hybrid = false;
    opts.include_dlssg = false;
    opts.include_fsr = false;
    opts.include_osr = false;
    opts.include_3x = true;
    opts.include_4x = true;
    opts.stop_at_refresh = stop_at_refresh;
    return opts;
}

inline BenchmarkOptions benchmark_preset_complete(bool aer, bool stop_at_refresh = false) noexcept {
    auto opts = benchmark_preset_optical(aer, stop_at_refresh);
    opts.include_hybrid = true;
    opts.include_dlssg = true;
    opts.include_fsr = true;
    return opts;
}

inline BenchmarkOptions benchmark_preset_aer_osr(bool has_osr, bool with_vectors = true, bool stop_at_refresh = false) noexcept {
    auto opts = with_vectors ? benchmark_preset_complete(true, stop_at_refresh)
                             : benchmark_preset_optical(true, stop_at_refresh);
    opts.mode = BenchmarkMode::aer;
    opts.include_osr = has_osr;
    return opts;
}

inline void benchmark_limit_independent(std::vector<BenchmarkStep>& steps, std::size_t next,
    unsigned rife_max_multiplier, unsigned dlssg_max_multiplier, bool aer) {
    const auto begin = steps.begin() + std::min(next, steps.size());
    steps.erase(std::remove_if(begin, steps.end(), [&](const auto& step) {
        return (step.generation == 4 && unsigned(step.multiplier) > rife_max_multiplier) ||
            (!(step.aer != 0 || (step.afw == 0 && aer)) && step.generation == 2 &&
                dlssg_max_multiplier && unsigned(step.multiplier) > dlssg_max_multiplier);
    }), steps.end());
}

inline std::vector<BenchmarkStep> benchmark_plan_for_options(const BenchmarkOptions& opts,
    int quality, unsigned gpu_vendor, bool uevr_osr, bool has_osr_source) {
    std::vector<BenchmarkStep> steps;
    quality = xrfg::rife_resolution_preset(quality);
    const bool radeon = (gpu_vendor == 0x1002);
    const bool aer_mode = (opts.mode == BenchmarkMode::aer);
    const bool with_osr = aer_mode && opts.include_osr && has_osr_source;
    const bool use_nvidia_flow = !radeon;
    const bool use_fidelity_flow = radeon || opts.include_fidelityfx;

    const auto add = [&](int method, int backend, int factor, const std::string& name,
                         bool disabled, int osr_variant, bool raw_aer) {
        BenchmarkStep step{};
        step.generation = method;
        step.backend = backend;
        step.multiplier = factor;
        step.rife_quality = quality;
        step.disabled = disabled;
        step.aer = raw_aer ? 1 : 0;
        step.afw = osr_variant >= 0 ? 3 : 0;
        if (osr_variant >= 0) {
            step.osr = 2;
            step.osr_lower_quality = osr_variant;
        }
        if (disabled) {
            if (osr_variant >= 0)
                step.label = osr_variant ? "OSR faster / only" : "OSR / only";
            else if (with_osr)
                step.label = "Native (No OSR / No FG)";
            else
                step.label = "Native (FG Off)";
        } else {
            const std::string prefix = osr_variant >= 0
                ? (osr_variant ? "OSR faster / " : "OSR / ")
                : (raw_aer ? "AER / " : "");
            const std::string suffix = raw_aer
                ? (factor == 4 ? " 2X FPS" : " Stereo (1X FPS)")
                : (" " + std::to_string(factor) + "X");
            step.label = prefix + name + suffix;
        }
        steps.push_back(std::move(step));
    };

    const auto add_optical = [&](int factor, int osr_variant, bool raw_aer) {
        if (!opts.include_optical) return;
        if (use_nvidia_flow) add(0, 1, factor, "OpticalFlow NVIDIA", false, osr_variant, raw_aer);
        if (use_fidelity_flow) add(0, 0, factor, "OpticalFlow FidelityFX", false, osr_variant, raw_aer);
    };
    const auto add_hybrid = [&](int factor, int osr_variant, bool raw_aer) {
        if (!opts.include_hybrid) return;
        if (use_nvidia_flow) add(3, 1, factor, "Hybrid NVIDIA", false, osr_variant, raw_aer);
        if (use_fidelity_flow) add(3, 0, factor, "Hybrid FidelityFX", false, osr_variant, raw_aer);
    };
    const auto add_rife = [&](int factor, int osr_variant, bool raw_aer) {
        if (!opts.include_rife) return;
        add(4, 2, factor, "RIFE " + std::string(benchmark_rife_quality_label(quality)), false, osr_variant, raw_aer);
    };

    // Baselines first.
    if (with_osr) {
        for (int variant : {0, 1}) add(0, use_nvidia_flow ? 1 : 0, 2, "only", true, variant, false);
        add(0, use_nvidia_flow ? 1 : 0, 2, "disabled", true, -1, true);
    } else {
        add(0, use_nvidia_flow ? 1 : 0, 2, "disabled", true, -1, aer_mode);
    }

    std::vector<int> factors{2};
    if (opts.include_3x) factors.push_back(3);
    if (opts.include_4x) factors.push_back(4);

    for (int factor : factors) {
        if (with_osr) {
            for (int variant : {0, 1}) {
                add_optical(factor, variant, false);
                add_rife(factor, variant, false);
                // UEVR OSR publishes synthesized per-eye guides, so Hybrid works with OSR there.
                if (uevr_osr) add_hybrid(factor, variant, false);
            }
        }
        const bool raw_aer = aer_mode;
        if (raw_aer && factor == 3) continue; // AER supports 2X and 4X only.
        add_optical(factor, -1, raw_aer);
        add_rife(factor, -1, raw_aer);
        add_hybrid(factor, -1, raw_aer);
        if (opts.include_dlssg && !radeon) add(2, 0, factor, "DLSS-G", false, -1, raw_aer);
        if (opts.include_fsr && (factor == 2 || raw_aer)) add(1, 0, factor, "FSR", false, -1, raw_aer);
    }

    return steps;
}

inline std::vector<BenchmarkStep> benchmark_execution_plan(const BenchmarkOptions& opts,
    int rife_quality, unsigned gpu_vendor, bool uevr_osr, bool has_osr_source,
    unsigned rife_max_multiplier = 4, unsigned dlssg_max_multiplier = 0) {
    auto steps = benchmark_plan_for_options(opts, rife_quality, gpu_vendor, uevr_osr, has_osr_source);
    filter_radeon_benchmark_plan(steps, gpu_vendor);
    benchmark_limit_independent(steps, 0, rife_max_multiplier, dlssg_max_multiplier, opts.mode == BenchmarkMode::aer);
    if (opts.mode == BenchmarkMode::aer && opts.include_osr && has_osr_source) {
        // Enter RIFE once after the other methods. AER is already selected
        // there, and each pair of OSR variants shares the same multiplier.
        const auto rife_begin = std::stable_partition(steps.begin(), steps.end(),
            [](const auto& step) { return step.generation != 4; });
        std::stable_partition(rife_begin, steps.end(),
            [](const auto& step) { return step.aer == 1; });
    }
    return steps;
}

inline std::vector<BenchmarkStep> benchmark_export_plan(const BenchmarkOptions& opts,
    int rife_quality, unsigned gpu_vendor, bool uevr_osr, bool has_osr_source) {
    auto steps = benchmark_plan_for_options(opts, rife_quality, gpu_vendor, uevr_osr, has_osr_source);
    filter_radeon_benchmark_plan(steps, gpu_vendor);
    return steps;
}
// Convenience wrapper matching the prior signature (Independent-only).
inline std::vector<BenchmarkStep> benchmark_independent_plan(bool full, bool aer_osr, int quality, bool aer,
    unsigned gpu_vendor = 0x10de, bool uevr_osr = false) {
    const auto opts = aer_osr ? benchmark_preset_aer_osr(true, true)
        : (full ? benchmark_preset_complete(aer) : benchmark_preset_optical(aer));
    return benchmark_plan_for_options(opts, quality, gpu_vendor, uevr_osr, aer_osr);
}

inline Settings benchmark_settings(Settings saved, const BenchmarkStep& step) {
    const auto original = saved;
    saved.ofr_enabled = (step.aer != 0);
    select_generation(saved, step.generation, step.backend);
    if (step.generation == 3) saved.hybrid_backend = step.backend;
    saved.enabled = !step.disabled;
    saved.afw_only = false; // Never inherit a stale reconstruction-only flag into benchmark trials.
    saved.auto_multiplier = false; // Benchmark trials evaluate fixed multipliers deterministically.
    saved.motion_vectors = (step.generation > 0 && step.generation < 4) ? 1 : 0;
    if (step.generation == 4) {
        // Keep the user's selected RIFE model instead of forcing 4.4.
        saved.rife_model = original.rife_model;
        saved.rife_legacy = original.rife_legacy;
        saved.rife_anti_shimmer = original.rife_anti_shimmer;
        saved.rife_resolution = step.rife_quality;
        saved.rife_multiplier = step.multiplier;
        saved.triple_frame_gen = false;
    } else {
        saved.frame_multiplier = step.multiplier;
        saved.triple_frame_gen = (step.multiplier >= 3);
    }
    saved.afw_mode = step.afw;
    if (saved.afw_mode != 0) saved.afw_shading_rate = 0;
    if (step.osr >= 0) saved.luke_osr = step.osr;
    if (step.osr_lower_quality >= 0) saved.luke_osr_lower_quality = (step.osr_lower_quality != 0);
    // Preserve user's dormant pacing preferences.
    saved.pacing_mode = original.pacing_mode;
    saved.increase_buffer = original.increase_buffer;
    saved.lower_vram = original.lower_vram;
    saved.separate_synthesis = original.separate_synthesis;
    return sanitize(saved);
}

inline bool benchmark_requires_game_vectors(const Settings& settings) noexcept {
    return settings.enabled && settings.frame_generation > 0 && settings.frame_generation < 4;
}

// Terminal generation states that cannot recover within a 10s trial.
// Returns nullptr when the route is healthy, warming up, or still transient.
inline const char* benchmark_terminal_failure_reason(const Settings& s,
    const RuntimeStatus& rt, bool has_generated, bool has_vectors) noexcept {
    if (!s.enabled || s.frame_generation == 4) return nullptr;
    const auto st = rt.generation_state;
    if (st == GenerationState::unavailable) return "skipped: feature unavailable";
    if (st == GenerationState::runtime_missing) return "skipped: runtime missing";
    if (st == GenerationState::initialization_failed) return "skipped: initialization failed";
    if (st == GenerationState::native_declined && s.frame_generation == 2 && !has_generated)
        return "skipped: DLSS-G declined";
    if (st == GenerationState::multi_frame_unsupported && generation_multiplier(s) >= 3)
        return "skipped: multi-frame unsupported";
    if (benchmark_requires_game_vectors(s) && !has_vectors) {
        switch (st) {
        case GenerationState::missing_motion: return "skipped: no game motion vectors";
        case GenerationState::missing_depth: return "skipped: no game depth";
        case GenerationState::invalid_guides:
        case GenerationState::invalid_stereo:
        case GenerationState::output_mismatch:
        case GenerationState::queue_mismatch: return "skipped: incompatible game guides";
        default: break;
        }
    }
    return nullptr;
}

inline double benchmark_mean(const std::vector<double>& values) noexcept {
    double total{};
    for (double value : values) total += value;
    return values.empty() ? 0 : total / values.size();
}

inline double benchmark_median(std::vector<double> values) {
    if (values.empty()) return 0;
    std::sort(values.begin(), values.end());
    const auto middle = values.size() / 2;
    return values.size() % 2 ? values[middle] : (values[middle - 1] + values[middle]) / 2;
}

struct BenchmarkSamples {
    std::vector<double> fps, latency, refresh_hz;
    std::vector<double> gpu_usage, cpu_usage;
    std::vector<std::uint64_t> fps_times;
    BenchmarkCadenceSamples delivery, accepted;
    unsigned delivery_source{};
    std::uint64_t last_ms{};
    bool generated{};
    void observe(const InterfaceTelemetry& m, std::uint64_t started, std::uint64_t end) {
        if (!m.updated_ms || m.updated_ms == last_ms || m.updated_ms < started + kBenchmarkSettleMs || m.updated_ms >= end) return;
        last_ms = m.updated_ms;
        const bool source_valid = m.output_source == InterfaceSource::steamvr_delivery ||
            m.output_source == InterfaceSource::steamvr_scene_delivery ||
            m.output_source == InterfaceSource::accepted_scene_submissions ||
            m.output_source == InterfaceSource::runtime_accepted_delivery;
        if (source_valid) {
            delivery_source = static_cast<unsigned>(m.output_source);
            delivery.observe(m.output_cadence, delivery_source, m.updated_ms, started + kBenchmarkSettleMs);
            accepted.observe(m.accepted_cadence, 1, m.updated_ms, started + kBenchmarkSettleMs);
        } else {
            delivery.unavailable();
            accepted.unavailable();
        }
        if (source_valid && m.rates_valid && std::isfinite(m.output_fps) && m.output_fps >= 0) {
            fps.push_back(m.output_fps);
            fps_times.push_back(m.updated_ms);
        }
        if (m.cycle_estimated_valid && std::isfinite(m.cycle_estimated_ms) && m.cycle_estimated_ms >= 0)
            latency.push_back(m.cycle_estimated_ms);
        generated |= m.generating;
        if (std::isfinite(m.display_hz) && m.display_hz > 0) refresh_hz.push_back(m.display_hz);
    }
    void observe_utilization(const GpuUsageStatus& gpu, const CpuUsageStatus& cpu, std::uint64_t now_ms) {
        if (gpu.valid && gpu.updated_ms && now_ms >= gpu.updated_ms && now_ms - gpu.updated_ms < 2500 &&
            std::isfinite(gpu.percent) && gpu.percent >= 0.0 && gpu.percent <= 100.0)
            gpu_usage.push_back(gpu.percent);
        if (cpu.valid && cpu.updated_ms && now_ms >= cpu.updated_ms && now_ms - cpu.updated_ms < 2500 &&
            std::isfinite(cpu.percent) && cpu.percent >= 0.0 && cpu.percent <= 100.0)
            cpu_usage.push_back(cpu.percent);
    }
};

inline constexpr double kBenchmarkLatencyWindowMs = 5.0;

inline double benchmark_sample_mean(const BenchmarkSamples& samples) {
    if (samples.fps.empty()) return 0;
    if (samples.fps_times.size() == samples.fps.size() && samples.fps.size() > 1) {
        double sum{}, duration{};
        for (std::size_t i = 1; i < samples.fps.size(); ++i) {
            if (samples.fps_times[i] <= samples.fps_times[i - 1]) continue;
            const double dt = double(samples.fps_times[i] - samples.fps_times[i - 1]);
            sum += (samples.fps[i - 1] + samples.fps[i]) * .5 * dt;
            duration += dt;
        }
        if (duration > 0) return sum / duration;
    }
    double sum{};
    for (double x : samples.fps) sum += x;
    return sum / samples.fps.size();
}

struct BenchmarkScore {
    double fps{}, latency{}, fps_range{}, latency_range{};
    bool valid{};
    bool vectors{}, afw_only{};
    int shading{};
    std::uint32_t eye_long_side{};
    double display_hz{};
    bool triple{}, rife{};
    double fps_min{-1};
    bool osr{}, osr_lower_quality{};
    // fps is the mean used by selection; old CSV medians remain separate.
    double fps_median{};
    bool cadence_valid{};
    double frame_jitter_ms{-1}, frame_p95_ms{-1}, frame_p99_ms{-1}, late_percent{-1};
    std::uint64_t counted_intervals{}, missed_slots{};
    double observed_seconds{};
    unsigned mean_source{}; // 1 output cadence, 2 accepted unique cadence, 3 sampled estimate
    unsigned delivery_source{};
    bool cadence_incomplete{};
};

inline BenchmarkScore benchmark_score(const BenchmarkSamples& samples, bool complete) {
    const auto measured = [](const auto& values, bool zero = false) {
        return values.size() >= 2 && std::all_of(values.begin(), values.end(), [&](double x) {
            return std::isfinite(x) && (zero ? x >= 0 : x > 0);
        });
    };
    if (!complete || !measured(samples.fps, true) || !measured(samples.latency)) return {};
    const auto fps = std::minmax_element(samples.fps.begin(), samples.fps.end());
    const auto latency = std::minmax_element(samples.latency.begin(), samples.latency.end());
    BenchmarkScore result{benchmark_sample_mean(samples), benchmark_median(samples.latency),
        *fps.second - *fps.first, *latency.second - *latency.first, true};
    result.fps_min = *fps.first;
    result.fps_median = benchmark_median(samples.fps);
    result.display_hz = benchmark_median(samples.refresh_hz);
    result.mean_source = 3;
    result.delivery_source = samples.delivery_source;
    const auto delivery = samples.delivery.stats(result.display_hz);
    const auto accepted = samples.accepted.stats(result.display_hz);
    result.cadence_incomplete = (samples.delivery.attempted() && !delivery.valid) ||
        (samples.accepted.attempted() && !accepted.valid);
    if (delivery.valid) {
        const bool unique = accepted.valid && accepted.mean_fps < delivery.mean_fps;
        const auto& count = unique ? accepted : delivery;
        result.fps = count.mean_fps;
        result.mean_source = unique ? 2 : 1;
        result.counted_intervals = count.frames;
        result.observed_seconds = count.seconds;
        result.cadence_valid = accepted.valid;
        result.frame_jitter_ms = delivery.jitter_ms;
        result.frame_p95_ms = delivery.p95_ms;
        result.frame_p99_ms = delivery.p99_ms;
        result.late_percent = delivery.late_percent;
        result.missed_slots = delivery.missed_slots;
    }
    result.valid = std::isfinite(result.fps) && result.fps > 0;
    return result;
}

inline bool benchmark_at_refresh(const BenchmarkScore& score) {
    if (!score.valid || score.display_hz <= 0 || score.fps + .05 < score.display_hz || score.cadence_incomplete) return false;
    if (score.cadence_valid)
        return score.missed_slots == 0 && score.frame_p99_ms >= 0 &&
            score.frame_p99_ms <= 1.25 * 1000.0 / score.display_hz;
    return score.fps_min >= 0 && score.fps_min + .001 >= score.display_hz - .1;
}

inline auto benchmark_stability_key(const BenchmarkScore& s) {
    return std::tuple{s.cadence_valid ? 0 : 1,
        s.cadence_valid ? s.late_percent : 0.0,
        s.cadence_valid ? s.frame_jitter_ms : s.fps_range,
        s.cadence_valid ? s.frame_p99_ms : s.latency_range};
}

inline bool benchmark_stability_equivalent(const BenchmarkScore& a, const BenchmarkScore& b) {
    if (a.cadence_valid != b.cadence_valid) return false;
    if (a.cadence_valid)
        return a.late_percent <= b.late_percent + 1e-6 &&
            a.frame_jitter_ms <= b.frame_jitter_ms + .05 && a.frame_p99_ms <= b.frame_p99_ms + .1;
    return a.fps_range <= b.fps_range + .05 && a.latency_range <= b.latency_range + .1;
}

inline std::optional<std::size_t> benchmark_best(const std::vector<BenchmarkScore>& scores, bool osr_suite = false) {
    constexpr double epsilon = 1e-6;
    std::vector<std::size_t> pool;
    for (std::size_t i = 0; i < scores.size(); ++i) {
        const auto& s = scores[i];
        if (!s.valid) continue;
        if (osr_suite && s.shading != 0 && s.shading != 4) continue;
        pool.push_back(i);
    }
    if (pool.empty()) return {};
    const auto full_quality = [&](std::size_t i) { return scores[i].shading == 0 && !scores[i].osr_lower_quality; };
    // Reconstruction-only is an explicit quality/latency preference, before the ordinary
    // full-refresh lock. Prefer normal quality when both results reach 90% Hz.
    {
        std::vector<std::size_t> afw;
        for (const auto i : pool)
            if (scores[i].afw_only && scores[i].display_hz > 0 &&
                scores[i].fps + 1e-3 >= scores[i].display_hz * .9)
                afw.push_back(i);
        if (!afw.empty()) {
            const bool full = std::any_of(afw.begin(), afw.end(), [&](auto i) { return full_quality(i); });
            if (full) std::erase_if(afw, [&](auto i) { return !full_quality(i); });
            pool = std::move(afw);
        }
    }
    const auto at_refresh = [&](const auto& score) { return benchmark_at_refresh(score); };
    const bool capped_pool = std::any_of(pool.begin(), pool.end(), [&](auto i) { return at_refresh(scores[i]); });
    if (capped_pool) std::erase_if(pool, [&](auto i) { return !at_refresh(scores[i]); });
    const bool normal_sufficient = std::any_of(pool.begin(), pool.end(), [&](auto i) {
        const auto& s = scores[i];
        return !s.triple && (s.display_hz <= 0 || s.fps + 1e-3 >= s.display_hz * .66);
    });
    std::erase_if(pool, [&](auto i) { return scores[i].triple && (normal_sufficient || scores[i].display_hz <= 0); });
    if (osr_suite) {
        const bool has_full_quality = std::any_of(pool.begin(), pool.end(), [&](auto i) {
            return full_quality(i) && scores[i].display_hz > 0 && scores[i].fps + 1e-3 >= scores[i].display_hz * .9;
        });
        if (has_full_quality) std::erase_if(pool, [&](auto i) { return !full_quality(i); });
    }
    if (pool.empty()) return {};
    const bool optical_at_refresh = std::any_of(pool.begin(), pool.end(), [&](auto i) {
        return !scores[i].vectors && at_refresh(scores[i]);
    });
    if (optical_at_refresh) std::erase_if(pool, [&](auto i) {
        return scores[i].vectors && !at_refresh(scores[i]);
    });
    const auto keep_fps = [&](auto& candidates) {
        if (capped_pool) return;
        double highest = 0;
        for (const auto i : candidates) highest = std::max(highest, scores[i].fps);
        std::erase_if(candidates, [&](auto i) { return highest - scores[i].fps > 1 + epsilon; });
    };
    auto ordinary = pool;
    keep_fps(ordinary);
    double optical_latency = std::numeric_limits<double>::infinity();
    double optical_fps = 0;
    const auto& optical_candidates = optical_at_refresh ? pool : ordinary;
    for (const auto i : optical_candidates)
        if (!scores[i].vectors && (!optical_at_refresh || at_refresh(scores[i]))) {
            optical_latency = std::min(optical_latency, scores[i].latency);
            optical_fps = std::max(optical_fps, scores[i].fps);
        }
    std::vector<std::size_t> vectors;
    if (optical_fps > 0)
        for (const auto i : pool)
            if (scores[i].vectors &&
                (optical_at_refresh ? at_refresh(scores[i]) : optical_fps - scores[i].fps <= 3 + epsilon) &&
                scores[i].latency <= optical_latency + kBenchmarkLatencyWindowMs + epsilon)
                vectors.push_back(i);
    keep_fps(vectors);
    pool = std::move(ordinary);
    for (auto i : vectors)
        if (std::find(pool.begin(), pool.end(), i) == pool.end()) pool.push_back(i);
    double lowest = std::numeric_limits<double>::infinity();
    for (const auto i : pool) lowest = std::min(lowest, scores[i].latency);
    std::erase_if(pool, [&](auto i) { return scores[i].latency - lowest > kBenchmarkLatencyWindowMs + epsilon; });
    const auto stable = *std::min_element(pool.begin(), pool.end(), [&](auto a, auto b) {
        return benchmark_stability_key(scores[a]) < benchmark_stability_key(scores[b]);
    });
    std::erase_if(pool, [&](auto i) { return !benchmark_stability_equivalent(scores[i], scores[stable]); });
    const bool vector = std::any_of(pool.begin(), pool.end(), [&](auto i) { return scores[i].vectors; });
    if (vector) std::erase_if(pool, [&](auto i) { return !scores[i].vectors; });
    const bool rife = std::any_of(pool.begin(), pool.end(), [&](auto i) { return scores[i].rife && !scores[i].vectors; });
    if (rife) std::erase_if(pool, [&](auto i) { return !scores[i].rife && !scores[i].vectors; });
    std::optional<std::size_t> best;
    for (const auto i : pool) {
        const auto& score = scores[i];
        if (score.latency - lowest > kBenchmarkLatencyWindowMs + epsilon) continue;
        const auto order = [](const auto& s) { return std::tuple{s.latency, -s.fps}; };
        if (!best || order(score) < order(scores[*best])) best = i;
    }
    return best;
}

// When stop_at_refresh is enabled, prune remaining 3X/4X tiers once any
// completed 2X (or OSR-only) candidate has already locked headset refresh.
inline void benchmark_prune_if_at_refresh(std::vector<BenchmarkStep>& plan, std::size_t next,
    const std::vector<BenchmarkScore>& scores) {
    if (next == 0 || next >= plan.size()) return;
    const bool locked = std::any_of(scores.begin(), scores.end(), [](const auto& s) {
        return !s.triple && (benchmark_at_refresh(s) ||
            (s.valid && s.afw_only && s.display_hz > 0 && s.fps + 1e-3 >= s.display_hz * .9));
    });
    if (!locked) return;
    plan.erase(std::remove_if(plan.begin() + next, plan.end(),
        [](const auto& step) { return !step.disabled && step.multiplier >= 3; }), plan.end());
}

// UI commands; the tray/desktop timer drives the suite while menus are hidden.
bool start_benchmark(const BenchmarkOptions& options) noexcept;
bool start_benchmark(bool full, bool aer_osr = false) noexcept;
void stop_benchmark() noexcept;
void tick_benchmark(std::uint64_t now_ms = 0) noexcept;
} // namespace xrfg::autonomous
