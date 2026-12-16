#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace xrfg {

enum class AutoMultiplierReason : std::uint32_t {
    none = 0,
    configured = 1,
    delivery_shortfall = 2,
    app_time_over_budget = 3,
    gpu_saturated = 4,
    headroom_step_down = 5,
};

struct AutoMultiplierConfig {
    bool enabled{};
    unsigned min_multiplier{2}; // 1 (optional warm passthrough) or 2
    unsigned max_multiplier{4}; // 2..6 (clamped >= min_multiplier)
    std::int64_t step_up_window_ns{1'500'000'000LL};
    std::int64_t step_up_cooldown_ns{1'500'000'000LL};
    std::int64_t step_up_after_down_cooldown_ns{800'000'000LL};
    std::int64_t startup_grace_ns{2'500'000'000LL};
    std::int64_t step_down_base_ns{2'500'000'000LL};
    std::int64_t step_down_max_ns{20'000'000'000LL};
    std::int64_t step_down_cooldown_ns{750'000'000LL};
    std::int64_t deficit_clear_grace_ns{350'000'000LL};
    std::int64_t bounce_window_ns{4'500'000'000LL};
    std::int64_t backoff_decay_ns{30'000'000'000LL};
    std::int64_t pdh_startup_grace_ns{5'000'000'000LL};
    float step_up_app_ratio{1.04F};
    float step_up_gpu_ratio{0.97F};
    float step_up_delivery_ratio{0.96F};
    float step_down_cpu_ratio{0.92F};
    float step_down_cpu_no_pdh_ratio{0.72F};
    float step_down_gpu_ratio{0.95F};
    float step_down_gpu_min_ratio{0.78F};
    float step_down_delivery_ratio{0.985F};
    std::int64_t headroom_clear_grace_ns{1'100'000'000LL};
    std::int64_t gpu_sample_hold_ns{2'000'000'000LL};
    float compositor_gpu_ms{1.0F};
};

struct AutoMultiplierSample {
    std::int64_t now_ns{};
    std::int64_t physical_period_ns{};
    std::int64_t frame_interval_ns{};
    std::int64_t ofxr_wait_ns{};
    std::uint64_t delivered{};
    std::uint64_t expired{};
    std::uint64_t starved{};
    std::uint64_t idle{};
    float gpu_util_percent{};
    bool gpu_util_valid{};
    float synth_gpu_ms{};
    bool synth_gpu_valid{};
    bool synth_gpu_tail_only{};
};

struct AutoMultiplierDecision {
    unsigned multiplier{2};
    unsigned previous_multiplier{2};
    bool changed{};
    AutoMultiplierReason reason{AutoMultiplierReason::none};
    float p90_app_ms{};
    float gpu_util_percent{};
    float projected_lower_gpu_ratio{};
    float delivered_ratio{1.0F};
    float learned_synth_ms{};
    std::int64_t active_backoff_ns{};
    // Bitmask: 0=delivery_clean, 1=cpu_ok, 2=gpu_ok, 3=gpu_valid, 4=headroom_armed, 5=deficit_armed
    std::uint32_t diagnostic_flags{};
};

// Independent-pacing adaptive FG multiplier controller.
// Pure state machine (no locks, OS calls, or allocations) so it can be driven
// per source frame and tested deterministically.
class AutoMultiplierController {
public:
    AutoMultiplierController() noexcept { reset_backoff(); }

    void reset() noexcept {
        const auto saved = config_;
        *this = {};
        configure(saved);
    }

    void configure(AutoMultiplierConfig cfg) noexcept {
        cfg.min_multiplier = std::clamp(cfg.min_multiplier, 1U, kMaxMultiplier);
        cfg.max_multiplier = std::clamp(cfg.max_multiplier, cfg.min_multiplier, kMaxMultiplier);
        const bool newly_enabled = cfg.enabled && !config_.enabled;
        const bool min_changed = cfg.min_multiplier != config_.min_multiplier;
        const bool max_changed = cfg.max_multiplier != config_.max_multiplier;
        config_ = cfg;
        if (!config_.enabled) {
            current_ = config_.max_multiplier;
            clear_windows();
            return;
        }
        if (newly_enabled) {
            // Start at 2X (or 1X when the optional 1X floor is enabled).
            current_ = config_.min_multiplier;
            reset_backoff();
            clear_windows();
            last_transition_ns_ = 0;
            last_step_down_ns_ = 0;
            last_step_down_from_ = 0;
            last_step_down_proj_gpu_ = 0.F;
            first_sample_ns_ = 0;
            warmup_until_ns_ = 0;
            saw_pdh_ = false;
            last_gpu_util_ns_ = 0;
            last_gpu_util_percent_ = 0.F;
            return;
        }
        if (min_changed || max_changed) {
            reset_backoff();
            const unsigned clamped = std::clamp(current_, config_.min_multiplier, config_.max_multiplier);
            if (clamped != current_) {
                current_ = clamped;
                clear_windows();
            } else if (min_changed && config_.min_multiplier == 1U && current_ > 1U) {
                // Allow normal headroom evaluation to step down to 1X smoothly.
                headroom_since_ = 0;
            }
        }
    }

    [[nodiscard]] bool enabled() const noexcept { return config_.enabled; }
    [[nodiscard]] unsigned current() const noexcept { return current_; }
    [[nodiscard]] unsigned min_multiplier() const noexcept { return config_.min_multiplier; }
    [[nodiscard]] unsigned max_multiplier() const noexcept { return config_.max_multiplier; }
    [[nodiscard]] float learned_synth_ms(unsigned m) const noexcept {
        return m >= 1U && m <= kMaxMultiplier ? learned_synth_ms_[m] : 0.F;
    }
    [[nodiscard]] float learned_tail_ms(unsigned m) const noexcept {
        return m >= 1U && m <= kMaxMultiplier ? learned_tail_ms_[m] : 0.F;
    }
    [[nodiscard]] std::int64_t boundary_backoff_ns(unsigned lower_multiplier) const noexcept {
        return lower_multiplier >= 1U && lower_multiplier < kMaxMultiplier
            ? boundary_backoff_ns_[lower_multiplier] : config_.step_down_base_ns;
    }
    [[nodiscard]] float boundary_gpu_ratio(unsigned lower_multiplier) const noexcept {
        return lower_multiplier >= 1U && lower_multiplier < kMaxMultiplier
            ? boundary_gpu_ratio_[lower_multiplier] : config_.step_down_gpu_ratio;
    }

    AutoMultiplierDecision observe(const AutoMultiplierSample& s) noexcept {
        AutoMultiplierDecision out{};
        out.multiplier = current_;
        out.previous_multiplier = current_;
        out.gpu_util_percent = s.gpu_util_valid ? s.gpu_util_percent : 0.F;
        out.learned_synth_ms = learned_synth_ms_[current_] > 0.F
            ? learned_synth_ms_[current_] : learned_tail_ms_[current_];
        if (current_ > 1U) out.active_backoff_ns = boundary_backoff_ns_[current_ - 1U];

        if (!config_.enabled || s.now_ns <= 0 ||
            s.physical_period_ns < 2'000'000LL || s.physical_period_ns > 50'000'000LL) {
            return out;
        }

        if (first_sample_ns_ == 0) {
            first_sample_ns_ = s.now_ns;
            warmup_until_ns_ = s.now_ns + config_.startup_grace_ns;
        }
        const bool incoming_gpu_valid =
            s.gpu_util_valid && std::isfinite(s.gpu_util_percent) && s.gpu_util_percent >= 0.F;
        if (incoming_gpu_valid) {
            const float clamped_gpu = std::clamp(s.gpu_util_percent, 0.F, 100.F);
            saw_pdh_ = true;
            const bool new_pdh_reading = !smoothed_gpu_util_valid_ ||
                (s.now_ns - smoothed_gpu_util_ns_ >= 450'000'000LL) ||
                std::fabs(clamped_gpu - last_gpu_util_percent_) >= 0.05F;
            last_gpu_util_percent_ = clamped_gpu;
            last_gpu_util_ns_ = s.now_ns;
            if (new_pdh_reading) {
                if (!smoothed_gpu_util_valid_) {
                    smoothed_gpu_util_percent_ = clamped_gpu;
                } else {
                    // Track falling GPU load faster so step-down responds promptly
                    // after leaving heavy scenes, while still filtering brief upward jitter.
                    const float alpha = clamped_gpu < smoothed_gpu_util_percent_ ? 0.45F : 0.25F;
                    smoothed_gpu_util_percent_ =
                        smoothed_gpu_util_percent_ * (1.0F - alpha) + clamped_gpu * alpha;
                }
                smoothed_gpu_util_valid_ = true;
                smoothed_gpu_util_ns_ = s.now_ns;
            }
        }
        const bool effective_gpu_valid = incoming_gpu_valid ||
            (last_gpu_util_ns_ > 0 && s.now_ns >= last_gpu_util_ns_ &&
             s.now_ns - last_gpu_util_ns_ <= config_.gpu_sample_hold_ns);
        const float effective_gpu_percent = effective_gpu_valid ? last_gpu_util_percent_ : 0.F;
        const float step_down_gpu_percent = (effective_gpu_valid && smoothed_gpu_util_valid_)
            ? smoothed_gpu_util_percent_ : effective_gpu_percent;
        out.gpu_util_percent = effective_gpu_percent;

        // First observation or clock/counter discontinuity: prime baselines.
        if (last_now_ns_ == 0 || s.now_ns <= last_now_ns_ ||
            s.physical_period_ns != last_period_ns_ ||
            s.delivered < last_delivered_ || s.expired < last_expired_ ||
            s.starved < last_starved_ || s.idle < last_idle_) {
            sync_baselines(s);
            clear_windows();
            return out;
        }

        const std::int64_t elapsed = s.now_ns - last_now_ns_;
        const std::int64_t p = s.physical_period_ns;
        const std::int64_t cur_budget = static_cast<std::int64_t>(current_) * p;
        const std::int64_t pause_limit = cur_budget * 4LL;

        const std::uint64_t d_delivered = s.delivered - last_delivered_;
        const std::uint64_t d_expired = s.expired - last_expired_;
        const std::uint64_t d_idle = s.idle - last_idle_;
        sync_baselines(s);

        // Pause / loading / shader-compile gap: do not mistake a freeze for steady load.
        if (elapsed > pause_limit ||
            (s.frame_interval_ns > 0 && s.frame_interval_ns > pause_limit)) {
            clear_windows();
            warmup_until_ns_ = s.now_ns + config_.startup_grace_ns;
            return out;
        }

        // Smooth learned synthesis GPU cost for the active multiplier.
        // Keep full-batch and streamed-first tail-only measurements separate so
        // they are never subtracted against each other across tiers, and bias
        // toward clean uncontended samples so single-frame GPU spikes don't stick.
        if (current_ >= 2U && s.synth_gpu_valid && std::isfinite(s.synth_gpu_ms) &&
            s.synth_gpu_ms >= 0.F && s.synth_gpu_ms < 50.F) {
            float& slot = s.synth_gpu_tail_only ? learned_tail_ms_[current_] : learned_synth_ms_[current_];
            if (slot <= 0.F) {
                slot = s.synth_gpu_ms;
            } else if (s.synth_gpu_ms < slot) {
                slot = slot * 0.70F + s.synth_gpu_ms * 0.30F;
            } else if (s.synth_gpu_ms <= slot * 1.5F) {
                slot = slot * 0.85F + s.synth_gpu_ms * 0.15F;
            }
            out.learned_synth_ms = learned_synth_ms_[current_] > 0.F
                ? learned_synth_ms_[current_] : learned_tail_ms_[current_];
        }

        // Record uncapped app active frame time (wall interval minus OFXR pacing wait).
        const std::int64_t raw_interval = s.frame_interval_ns > 0 ? s.frame_interval_ns : elapsed;
        const std::int64_t wait_clamped = std::clamp<std::int64_t>(s.ofxr_wait_ns, 0LL, raw_interval);
        const std::int64_t active_ns = std::max<std::int64_t>(0LL, raw_interval - wait_clamped);
        push_app_sample(s.now_ns, active_ns);

        // Rolling ~1.0 s delivery cadence window.
        // Count only actual missed/replayed frames (expired + idle).
        // `starved` fires on any >=2 ms readiness wait even during locked 90 Hz delivery.
        push_delivery_sample(s.now_ns, elapsed, d_delivered, d_expired + d_idle);

        const auto [app_count, p90_app_ns] = compute_p90_app(s.now_ns, 1'500'000'000LL);
        out.p90_app_ms = static_cast<float>(p90_app_ns) * 1e-6F;

        const auto [deliv_valid, deliv_ratio, deliv_drops] = compute_delivery_window(s.now_ns, p, 1'000'000'000LL);
        out.delivered_ratio = deliv_valid ? deliv_ratio : 1.0F;

        // Confirm a clean step-down once we have stayed in the lower tier past
        // bounce_window_ns without bouncing: recover its backoff and GPU ceiling.
        if (last_step_down_ns_ > 0 && last_step_down_from_ == current_ + 1U &&
            s.now_ns - last_step_down_ns_ > config_.bounce_window_ns) {
            if (current_ >= 1U && current_ < kMaxMultiplier) {
                boundary_backoff_ns_[current_] = std::max(
                    config_.step_down_base_ns, boundary_backoff_ns_[current_] / 2LL);
                boundary_gpu_ratio_[current_] = std::min(
                    config_.step_down_gpu_ratio, boundary_gpu_ratio_[current_] + 0.03F);
            }
            last_step_down_ns_ = 0;
            last_step_down_from_ = 0;
        }

        // Decay bounce backoff slowly after sustained stability.
        if (last_transition_ns_ > 0 && last_backoff_decay_ns_ == 0) {
            last_backoff_decay_ns_ = last_transition_ns_;
        }
        if (last_backoff_decay_ns_ > 0 && s.now_ns - last_backoff_decay_ns_ >= config_.backoff_decay_ns) {
            for (unsigned b = 1U; b < kMaxMultiplier; ++b) {
                if (boundary_backoff_ns_[b] > config_.step_down_base_ns) {
                    boundary_backoff_ns_[b] = std::max(config_.step_down_base_ns, boundary_backoff_ns_[b] / 2LL);
                }
                if (boundary_gpu_ratio_[b] < config_.step_down_gpu_ratio) {
                    boundary_gpu_ratio_[b] = std::min(config_.step_down_gpu_ratio, boundary_gpu_ratio_[b] + 0.02F);
                }
            }
            last_backoff_decay_ns_ = s.now_ns;
        }

        const bool had_drop = (d_expired > 0 || d_idle > 0);
        const bool delivery_shortfall = deliv_valid && deliv_ratio < config_.step_up_delivery_ratio;
        const bool app_over_budget = app_count >= 4U &&
            (static_cast<double>(p90_app_ns) > static_cast<double>(cur_budget) * config_.step_up_app_ratio ||
             ((had_drop || delivery_shortfall) &&
              static_cast<double>(p90_app_ns) > static_cast<double>(cur_budget) * 0.96));
        const bool gpu_saturated = effective_gpu_valid &&
            effective_gpu_percent >= config_.step_up_gpu_ratio * 100.F &&
            (had_drop || delivery_shortfall ||
             (app_count >= 4U && static_cast<double>(p90_app_ns) > static_cast<double>(cur_budget) * 0.90));

        // --- 1. Step-UP evaluation ---
        if (current_ < config_.max_multiplier && s.now_ns >= step_up_cooldown_until_ &&
            s.now_ns >= warmup_until_ns_) {
            const bool deficient_now = delivery_shortfall || app_over_budget || gpu_saturated || deliv_drops >= 2U;
            if (deficient_now) {
                if (deficit_since_ == 0) deficit_since_ = s.now_ns;
                last_deficit_ns_ = s.now_ns;
                if (delivery_shortfall) deficit_reason_ = AutoMultiplierReason::delivery_shortfall;
                else if (app_over_budget) deficit_reason_ = AutoMultiplierReason::app_time_over_budget;
                else if (gpu_saturated) deficit_reason_ = AutoMultiplierReason::gpu_saturated;
                else if (deficit_reason_ == AutoMultiplierReason::none) deficit_reason_ = AutoMultiplierReason::delivery_shortfall;
            } else if (deficit_since_ != 0 && s.now_ns - last_deficit_ns_ >= config_.deficit_clear_grace_ns) {
                deficit_since_ = 0;
                last_deficit_ns_ = 0;
                deficit_reason_ = AutoMultiplierReason::none;
            }

            // Require sustained shortfall (not just an isolated slip) across step_up_window_ns.
            const bool sustained_pressure = delivery_shortfall || app_over_budget || gpu_saturated || deliv_drops >= 4U;
            if (deficit_since_ != 0 && sustained_pressure &&
                s.now_ns - deficit_since_ >= config_.step_up_window_ns) {
                const unsigned prev = current_;
                ++current_;
                // Bounce detection: stepping back up shortly after stepping down from this tier.
                if (last_step_down_ns_ > 0 && last_step_down_from_ == current_ &&
                    s.now_ns - last_step_down_ns_ <= config_.bounce_window_ns) {
                    auto& bo = boundary_backoff_ns_[prev];
                    bo = std::min(config_.step_down_max_ns, bo * 2LL);
                    if (last_step_down_proj_gpu_ > 0.F) {
                        boundary_gpu_ratio_[prev] = std::clamp(
                            std::min(boundary_gpu_ratio_[prev], last_step_down_proj_gpu_ - 0.03F),
                            config_.step_down_gpu_min_ratio, config_.step_down_gpu_ratio);
                    }
                }
                last_transition_ns_ = s.now_ns;
                last_backoff_decay_ns_ = s.now_ns;
                step_up_cooldown_until_ = s.now_ns + config_.step_up_cooldown_ns;
                step_down_cooldown_until_ = s.now_ns + config_.step_down_cooldown_ns;
                out.multiplier = current_;
                out.previous_multiplier = prev;
                out.changed = true;
                out.reason = deficit_reason_ != AutoMultiplierReason::none
                    ? deficit_reason_ : AutoMultiplierReason::delivery_shortfall;
                out.active_backoff_ns = boundary_backoff_ns_[current_ - 1U];
                clear_windows();
                return out;
            }
        } else {
            deficit_since_ = 0;
            last_deficit_ns_ = 0;
            deficit_reason_ = AutoMultiplierReason::none;
        }

        // --- 2. Step-DOWN evaluation ---
        if (deficit_since_ != 0) out.diagnostic_flags |= (1U << 5);
        if (effective_gpu_valid) out.diagnostic_flags |= (1U << 3);
        if (current_ > config_.min_multiplier && s.now_ns >= step_down_cooldown_until_) {
            const unsigned lower = current_ - 1U;
            const std::int64_t lower_budget = static_cast<std::int64_t>(lower) * p;
            const float p_ms = static_cast<float>(p) * 1e-6F;
            const float lower_budget_ms = static_cast<float>(lower) * p_ms;

            const bool pdh_unavailable_fallback = !effective_gpu_valid && !saw_pdh_ &&
                (s.now_ns - first_sample_ns_ >= config_.pdh_startup_grace_ns);
            const float cpu_threshold = pdh_unavailable_fallback
                ? config_.step_down_cpu_no_pdh_ratio : config_.step_down_cpu_ratio;

            const bool delivery_clean = deliv_drops <= 1U &&
                (!deliv_valid || deliv_ratio >= config_.step_down_delivery_ratio);
            const bool cpu_ok = app_count >= 6U &&
                static_cast<double>(p90_app_ns) <= static_cast<double>(lower_budget) * cpu_threshold;

            bool gpu_ok = false;
            if (effective_gpu_valid) {
                const float cur_cycle_ms = static_cast<float>(current_) * p_ms;
                const float busy_ms = (step_down_gpu_percent * 0.01F) * cur_cycle_ms;
                const float saved_synth = estimate_synth_savings_ms(current_, lower);
                const float saved_comp = std::min(config_.compositor_gpu_ms, busy_ms * 0.15F);
                const float projected_ms = std::max(0.F, busy_ms - saved_synth - saved_comp);
                const float projected_ratio = lower_budget_ms > 0.F ? (projected_ms / lower_budget_ms) : 1.F;
                out.projected_lower_gpu_ratio = projected_ratio;
                gpu_ok = projected_ratio <= boundary_gpu_ratio_[lower];
            } else if (pdh_unavailable_fallback) {
                // PDH genuinely unavailable on this system: rely on stricter CPU + clean delivery.
                gpu_ok = true;
            }

            if (delivery_clean) out.diagnostic_flags |= (1U << 0);
            if (cpu_ok) out.diagnostic_flags |= (1U << 1);
            if (gpu_ok) out.diagnostic_flags |= (1U << 2);

            if (delivery_clean && cpu_ok && gpu_ok) {
                if (headroom_since_ == 0) headroom_since_ = s.now_ns;
                last_headroom_ns_ = s.now_ns;
                out.diagnostic_flags |= (1U << 4);
                const std::int64_t hold_ns = boundary_backoff_ns_[lower];
                out.active_backoff_ns = hold_ns;
                if (s.now_ns - headroom_since_ >= hold_ns) {
                    const unsigned prev = current_;
                    current_ = lower;
                    last_step_down_ns_ = s.now_ns;
                    last_step_down_from_ = prev;
                    last_step_down_proj_gpu_ = out.projected_lower_gpu_ratio;
                    last_transition_ns_ = s.now_ns;
                    last_backoff_decay_ns_ = s.now_ns;
                    step_up_cooldown_until_ = s.now_ns + config_.step_up_after_down_cooldown_ns;
                    step_down_cooldown_until_ = s.now_ns + config_.step_down_cooldown_ns;
                    out.multiplier = current_;
                    out.previous_multiplier = prev;
                    out.changed = true;
                    out.reason = AutoMultiplierReason::headroom_step_down;
                    clear_windows();
                    return out;
                }
            } else if (delivery_clean && cpu_ok && headroom_since_ != 0 &&
                       out.projected_lower_gpu_ratio <= boundary_gpu_ratio_[lower] + 0.03F &&
                       s.now_ns - last_headroom_ns_ < config_.headroom_clear_grace_ns) {
                // Brief single-poll PDH wobble slightly above the ceiling: pause
                // progress without wiping already-earned headroom time.
                headroom_since_ += elapsed;
                out.diagnostic_flags |= (1U << 4);
            } else {
                headroom_since_ = 0;
                last_headroom_ns_ = 0;
            }
        } else {
            headroom_since_ = 0;
            last_headroom_ns_ = 0;
        }

        return out;
    }

private:
    static constexpr unsigned kMaxMultiplier = 6U;
    static constexpr std::size_t kAppHistory = 48;
    static constexpr std::size_t kDeliveryHistory = 64;

    struct TimedValue {
        std::int64_t at_ns{};
        std::int64_t value_ns{};
    };
    struct DeliveryTick {
        std::int64_t at_ns{};
        std::int64_t elapsed_ns{};
        std::uint64_t delivered{};
        std::uint64_t drops{};
    };

    void reset_backoff() noexcept {
        boundary_backoff_ns_.fill(config_.step_down_base_ns);
        boundary_gpu_ratio_.fill(config_.step_down_gpu_ratio);
    }

    void clear_windows() noexcept {
        deficit_since_ = 0;
        last_deficit_ns_ = 0;
        deficit_reason_ = AutoMultiplierReason::none;
        headroom_since_ = 0;
        last_headroom_ns_ = 0;
        smoothed_gpu_util_valid_ = false;
        smoothed_gpu_util_ns_ = 0;
        app_head_ = 0;
        app_count_ = 0;
        deliv_head_ = 0;
        deliv_count_ = 0;
    }

    void sync_baselines(const AutoMultiplierSample& s) noexcept {
        last_now_ns_ = s.now_ns;
        last_period_ns_ = s.physical_period_ns;
        last_delivered_ = s.delivered;
        last_expired_ = s.expired;
        last_starved_ = s.starved;
        last_idle_ = s.idle;
    }

    void push_app_sample(std::int64_t at_ns, std::int64_t active_ns) noexcept {
        app_samples_[app_head_] = {at_ns, active_ns};
        app_head_ = (app_head_ + 1U) % kAppHistory;
        if (app_count_ < kAppHistory) ++app_count_;
    }

    void push_delivery_sample(std::int64_t at_ns, std::int64_t elapsed_ns,
                              std::uint64_t delivered, std::uint64_t drops) noexcept {
        deliv_samples_[deliv_head_] = {at_ns, elapsed_ns, delivered, drops};
        deliv_head_ = (deliv_head_ + 1U) % kDeliveryHistory;
        if (deliv_count_ < kDeliveryHistory) ++deliv_count_;
    }

    std::pair<std::size_t, std::int64_t> compute_p90_app(std::int64_t now_ns, std::int64_t window_ns) const noexcept {
        std::array<std::int64_t, kAppHistory> buf{};
        std::size_t n = 0;
        for (std::size_t i = 0; i < app_count_; ++i) {
            const auto& item = app_samples_[i];
            if (item.at_ns > 0 && now_ns >= item.at_ns && now_ns - item.at_ns <= window_ns) {
                buf[n++] = item.value_ns;
            }
        }
        if (n == 0) return {0, 0};
        std::sort(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(n));
        const std::size_t idx = std::min(n - 1U, (n * 9U) / 10U);
        return {n, buf[idx]};
    }

    struct DeliverySummary {
        bool valid{};
        float ratio{1.0F};
        std::uint64_t drops{};
    };

    DeliverySummary compute_delivery_window(std::int64_t now_ns, std::int64_t period_ns,
                                            std::int64_t window_ns) const noexcept {
        std::int64_t total_elapsed = 0;
        std::uint64_t total_delivered = 0;
        std::uint64_t total_drops = 0;
        for (std::size_t i = 0; i < deliv_count_; ++i) {
            const auto& item = deliv_samples_[i];
            if (item.at_ns > 0 && now_ns >= item.at_ns && now_ns - item.at_ns <= window_ns) {
                total_elapsed += item.elapsed_ns;
                total_delivered += item.delivered;
                total_drops += item.drops;
            }
        }
        DeliverySummary out{};
        out.drops = total_drops;
        if (total_elapsed < window_ns / 2 || period_ns <= 0) return out;
        out.valid = true;
        out.ratio = static_cast<float>(
            (static_cast<double>(total_delivered) * static_cast<double>(period_ns)) /
            static_cast<double>(total_elapsed));
        return out;
    }

    float estimate_synth_savings_ms(unsigned cur, unsigned lower) const noexcept {
        const float cur_full = cur >= 1U && cur <= kMaxMultiplier ? learned_synth_ms_[cur] : 0.F;
        const float lower_full = lower >= 1U && lower <= kMaxMultiplier ? learned_synth_ms_[lower] : 0.F;
        const float cur_tail = cur >= 1U && cur <= kMaxMultiplier ? learned_tail_ms_[cur] : 0.F;
        const float lower_tail = lower >= 1U && lower <= kMaxMultiplier ? learned_tail_ms_[lower] : 0.F;

        if (lower <= 1U) {
            if (cur_full > 0.F) return cur_full; // 2X -> 1X eliminates all synthesis GPU work.
            if (cur_tail > 0.F) return cur_tail * 2.5F; // Conservative S1+B estimate from B-only tail.
            return 0.F;
        }
        // 1. Exact full-batch difference only when lower_full is plausibly smaller than cur_full
        //    (noisy wall-clock contention on lower tiers can inflate lower_full close to cur_full).
        const float max_sane_lower_ratio =
            (cur == 3U && lower == 2U) ? 0.65F :
            (cur == 4U && lower == 3U) ? 0.78F :
            (cur == 5U && lower == 4U) ? 0.85F : 0.88F;
        if (cur_full > 0.F && lower_full > 0.F && lower_full < cur_full * max_sane_lower_ratio) {
            return std::max(0.F, cur_full - lower_full);
        }
        // 2. Full-batch measurement of current tier (or 4X full-batch for 3X -> 2X).
        float best = 0.F;
        if (cur_full > 0.F) {
            const float savings_fraction =
                (cur == 3U && lower == 2U) ? 0.45F :
                (cur == 4U && lower == 3U) ? 0.30F :
                (cur == 5U && lower == 4U) ? 0.22F : 0.18F;
            best = std::max(best, cur_full * savings_fraction);
        }
        if (cur == 3U && lower == 2U && learned_synth_ms_[4] > 0.F) {
            best = std::max(best, learned_synth_ms_[4] * 0.33F);
        }
        if (best > 0.F) return best;
        // 3. Streamed post-S1 tail fallback when no full-batch measurement exists yet.
        //    On isolated per-eye queues, 3X's post-S1 tail (S2+B) overlaps S1 so true
        //    3X -> 2X savings scale closely with the measured 3X tail.
        if (cur_tail > 0.F) {
            const float scale =
                (cur == 3U && lower == 2U) ? 1.15F :
                (cur == 4U && lower == 3U) ? 0.40F :
                (cur == 5U && lower == 4U) ? 0.28F : 0.22F;
            const float tail_diff = lower_tail > 0.F ? std::max(0.F, cur_tail - lower_tail) : 0.F;
            return std::max(tail_diff, cur_tail * scale);
        }
        // 4. Current tier unmeasured: extrapolate from known lower tier.
        if (lower_full > 0.F) {
            const float extra_fraction =
                (cur == 3U && lower == 2U) ? 0.45F :
                (cur == 4U && lower == 3U) ? 0.35F :
                (cur == 5U && lower == 4U) ? 0.25F : 0.20F;
            return lower_full * extra_fraction;
        }
        if (lower_tail > 0.F) {
            return lower_tail * 1.5F;
        }
        return 0.F;
    }

    AutoMultiplierConfig config_{};
    unsigned current_{2};
    std::int64_t first_sample_ns_{};
    std::int64_t warmup_until_ns_{};
    std::int64_t last_now_ns_{};
    std::int64_t last_period_ns_{};
    std::uint64_t last_delivered_{};
    std::uint64_t last_expired_{};
    std::uint64_t last_starved_{};
    std::uint64_t last_idle_{};
    bool saw_pdh_{};
    std::int64_t last_gpu_util_ns_{};
    float last_gpu_util_percent_{};
    bool smoothed_gpu_util_valid_{};
    std::int64_t smoothed_gpu_util_ns_{};
    float smoothed_gpu_util_percent_{};

    std::int64_t deficit_since_{};
    std::int64_t last_deficit_ns_{};
    AutoMultiplierReason deficit_reason_{AutoMultiplierReason::none};
    std::int64_t headroom_since_{};
    std::int64_t last_headroom_ns_{};
    std::int64_t step_up_cooldown_until_{};
    std::int64_t step_down_cooldown_until_{};
    std::int64_t last_step_down_ns_{};
    unsigned last_step_down_from_{};
    float last_step_down_proj_gpu_{};
    std::int64_t last_transition_ns_{};
    std::int64_t last_backoff_decay_ns_{};

    std::array<float, kMaxMultiplier + 1> learned_synth_ms_{};
    std::array<float, kMaxMultiplier + 1> learned_tail_ms_{};
    std::array<std::int64_t, kMaxMultiplier + 1> boundary_backoff_ns_{};
    std::array<float, kMaxMultiplier + 1> boundary_gpu_ratio_{};
    std::array<TimedValue, kAppHistory> app_samples_{};
    std::size_t app_head_{}, app_count_{};
    std::array<DeliveryTick, kDeliveryHistory> deliv_samples_{};
    std::size_t deliv_head_{}, deliv_count_{};
};

} // namespace xrfg
