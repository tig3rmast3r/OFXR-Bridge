#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
namespace xrfg {
// Absolute producer appointments. Missing a tick never creates a catch-up burst.
// Used only before rendering. Recovery may defer a future appointment, never
// hold a rendered image or trigger a catch-up burst.
class IndependentSourceClock {
    std::int64_t next_{},interval_{};
public:
    std::int64_t claim(std::int64_t now,std::int64_t physical,unsigned divisor) noexcept {
        physical=std::clamp<std::int64_t>(physical,2'000'000,50'000'000);
        const auto interval=physical*std::clamp(divisor,1U,6U);
        if(!next_) {
            interval_=interval;next_=now;
        } else if(interval_!=interval) {
            const auto diff=interval>interval_?interval-interval_:interval_-interval;
            if(diff<=physical/20) {
                // Sub-millisecond rounding jitter (e.g. 11,111,100 vs 11,111,111 ns):
                // keep the established phase intact.
                interval_=interval;
            } else {
                // Real multiplier/refresh transition (e.g. Auto 4X -> 3X): re-anchor
                // smoothly from the previous slot instead of bursting at `now`.
                const auto prev_anchor=next_-interval_;
                interval_=interval;
                next_=std::max(now,prev_anchor+interval_);
            }
        }
        if(now>next_+interval/4 || next_>now+interval*2)next_=now;
        const auto target=std::max(now,next_);next_+=interval;return target;
    }
    void defer_to(std::int64_t at) noexcept {next_=std::max(next_,at+interval_);}
    void postpone(std::int64_t delta) noexcept {if(next_)next_+=std::max(std::int64_t{},delta);}
    void advance(std::int64_t delta,std::int64_t floor=0) noexcept {
        if(!next_ || delta<=0)return;
        const auto target=next_-delta;
        next_=floor>0?std::min(next_,std::max(floor,target)):target;
    }
    void reset() noexcept {*this={};}
};
// Recovery uses a short evidence window, not an unbroken multi-second streak.
// A single observation with no ready image is not proof of lost native cadence.
// Real progress must cover99% of physical slots over the evidence window;
// no progress, a long pause or a changed period invalidates qualification.
class IndependentRecoveryWindow {
    std::int64_t period_{},started_{},last_{};
    std::uint64_t good_{};
    bool qualified_{};
public:
    void reset() noexcept {*this={};}
    bool observe(std::int64_t now,std::int64_t period,std::uint64_t good,
                 std::int64_t window=500'000'000) noexcept {
        if(period<=0 || now<=0){reset();return false;}
        const auto period_diff=period_>period?period_-period:period-period_;
        if(!period_ || period_diff>period/20 || !last_ || now<=last_ || now-last_>period*8) {
            reset();period_=period;started_=last_=now;return false;
        }
        period_=period;
        last_=now;good_+=good;
        const auto elapsed=now-started_;
        if(elapsed>=window) {
            qualified_=good_*static_cast<std::uint64_t>(period)*100>=static_cast<std::uint64_t>(elapsed)*99;
            started_=now;good_=0;
        }
        return qualified_;
    }
};
// Split AER can have two accepted packets while only one (or neither) has
// completed its private copy. That is GPU overlap, not surplus ready content.
// Keep the validated stereo policy; AER recovery uses the actual ready FIFO.
inline std::size_t independent_phase_ready_count(bool split_aer,
    std::size_t pending,std::size_t prepared) noexcept {
    return split_aer?prepared:pending;
}
// First synthetic of a reconstructed stereo pair, measured at native End.
// A queued GPU publication supplies its completed copy time.
struct IndependentPairHead {
    std::int64_t entered{},ready{};
    std::int64_t source_due{};
    std::int64_t binding_wait{-1}; // -1 outside the ordered D3D11 binding
    std::int64_t copy_queued{};
    std::int64_t source_ready{}; // synthesis completion QPC ns (independent of native copy sink depth)
};
// Explicit within-batch scheduling, carried with the source's End reservation.
// Offsets change accounting only; spacing protection retains the current
// native prediction while bounding compressed CPU handoffs.
struct IndependentRecoveryTiming {
    std::int64_t scheduled_offset{};
    bool accelerated{};
    bool protect_next_output{};
    bool source_queued{}; // prior generation/descriptor backlog, not a new GPU lateness sample
    // A previous GPU batch alone is normal overlap under the two-source cap.
    // It still cannot earn expiry reserve, but a completed native head can
    // prove excess phase age and authorize latency-reducing phase trimming.
    bool source_overlap_only{};
};
inline std::int64_t independent_phase_source_due(std::int64_t due,const IndependentRecoveryTiming& timing) noexcept {
    return timing.source_queued && !timing.source_overlap_only?0:due;
}
inline constexpr unsigned kIndependentOutputCredits=12;
// Acquire phase from distinct, completed source heads, never the smoothed
// residence of both outputs. Corrections consume only observed ready slack;
// native submission, prediction and GPU ownership do not wait for acquisition.
// Repeated consumer starvation or empty-queue idles raise the target by one
// display refresh per escalation tier (bounded at 2P) so source-side jitter
// stops starving delivery; sustained clean stretches where the top tier is not
// needed step the cushion back down one refresh at a time to zero.
class IndependentPhaseAcquisition {
    std::int64_t receipt_{},first_{},minimum_{},copy_minimum_{},last_{},cooldown_due_{};
    std::uint64_t progress_{};
    unsigned heads_{};
    std::int64_t advance_first_{},advance_max_{},advance_last_{};
    std::uint64_t advance_progress_{};
    unsigned advance_heads_{};
    std::int64_t cushion_{},advanced_{},cushion_cooldown_until_{};
    std::int64_t advance_start_age_{};
    bool advance_stuck_{},in_starved_streak_{};
    std::int64_t healthy_since_{},disturbance_window_start_{},last_disturbance_{},clean_since_{};
    unsigned disturbances_{},starved_streak_{};
    void clear() noexcept {
        first_=minimum_=copy_minimum_=last_=0;progress_=0;heads_=0;
        advance_first_=advance_max_=advance_last_=0;advance_progress_=0;advance_heads_=0;
    }
public:
    std::int64_t cushion() const noexcept {return cushion_;}
    std::int64_t observe(std::int64_t now,std::int64_t p,unsigned divisor,
        const IndependentPairHead& head,std::uint64_t fresh,bool missed,
        bool starved=false,std::int64_t elapsed=0,std::size_t pending=0,
        bool severe_starved=true) noexcept {
        const auto base_target=p/2+2'000'000;
        const auto max_cushion=2*p;
        const bool pause_gap=!elapsed || elapsed>std::int64_t(divisor)*p*4 || !fresh;
        if(pause_gap) {
            healthy_since_=0;
            disturbances_=0;disturbance_window_start_=0;last_disturbance_=0;
            in_starved_streak_=false;starved_streak_=0;
        }
        if(missed || starved) {
            clear();receipt_=std::max(receipt_,head.entered);
            clean_since_=0;
            // A real freeze/starvation slips the source clock forward and drains
            // the active cushion; reset the rebuild epoch on the first tick of
            // a disturbance (or on a replay), not mid-way through a starved-streak
            // rebuild.
            if(cushion_>0 && !advance_stuck_ && (missed || !in_starved_streak_)) {
                advanced_=0;advance_start_age_=0;
            }
            // Only steady full-rate sessions (past startup/loading) may arm the cushion,
            // and only on actual replays/expiries or waits crowding the grace ceiling.
            const bool armed=healthy_since_>0 && now-healthy_since_>=1'000'000'000LL;
            if((missed || severe_starved) && !pause_gap && armed && now>=cushion_cooldown_until_) {
                if(!disturbance_window_start_ || now-disturbance_window_start_>6'000'000'000LL) {
                    disturbance_window_start_=now;last_disturbance_=now;disturbances_=1;
                } else if(now-last_disturbance_>=500'000'000LL) {
                    // Collapse adjacent frames of a single glitch (<500ms) into one disturbance.
                    last_disturbance_=now;++disturbances_;
                }
                if(disturbances_>=2 && cushion_<max_cushion) {
                    cushion_=std::min(max_cushion,cushion_+p);
                    advance_stuck_=false;
                    disturbances_=0;disturbance_window_start_=0;last_disturbance_=0;
                    // Give each tier time to advance and settle before escalating further.
                    cushion_cooldown_until_=now+4'000'000'000LL;
                }
            }
            if(pause_gap){healthy_since_=0;in_starved_streak_=false;starved_streak_=0;return 0;}
            if(missed){in_starved_streak_=false;starved_streak_=0;return 0;}
            in_starved_streak_=true;
            // If a freeze left headAge pinned near 0ms so every frame starves
            // (ew > 2ms) without replaying, don't wait for a replay to break
            // the streak: allow a bounded rebuild step after 3 starved ticks.
            const auto target=base_target+cushion_;
            const auto cushion_slots=static_cast<std::size_t>(std::max<std::int64_t>(0,cushion_/p));
            const auto max_pending=std::min<std::size_t>(divisor+cushion_slots,kIndependentOutputCredits-1);
            if(cushion_>0 && !advance_stuck_ && advanced_<target && pending<max_pending &&
               fresh>=divisor && head.source_due>cooldown_due_) {
                if(++starved_streak_>=3) {
                    const auto starved_age=(head.source_ready>0 && head.source_ready<=head.entered)
                        ? (head.entered-head.source_ready)
                        : (head.ready>0 && head.ready<=head.entered ? head.entered-head.ready : std::int64_t{});
                    if(advanced_>=p*3/4 && starved_age<=advance_start_age_+p/4) {
                        advance_stuck_=true;advanced_=target;starved_streak_=0;return 0;
                    }
                    const auto step=std::min({p/2,std::max<std::int64_t>(0,target-starved_age),target-advanced_});
                    starved_streak_=0;
                    if(step>0) {
                        if(!advanced_)advance_start_age_=starved_age;
                        advanced_+=step;
                        cooldown_due_=head.source_due+2*std::int64_t(divisor)*p;
                        return -step;
                    }
                }
            } else starved_streak_=0;
            return 0;
        }
        in_starved_streak_=false;starved_streak_=0;
        if(!pause_gap && fresh>=divisor && elapsed<=std::int64_t(divisor)*p*2) {
            if(!healthy_since_)healthy_since_=now;
        } else if(fresh<divisor) {
            healthy_since_=0;
        }
        if(first_)progress_+=fresh;
        if(advance_first_)advance_progress_+=fresh;
        if(head.entered<=receipt_)return 0;
        receipt_=head.entered;
        const auto copy_age=head.entered-head.ready;
        const auto age=(head.source_ready>0 && head.source_ready<=head.entered)
            ? (head.entered-head.source_ready) : copy_age;
        // A head is sampled at the next source appointment, after its copy
        // completion can be retired on a later native cycle. Allow that source
        // interval, one native cycle and ordinary quarter-refresh jitter for
        // 3X/4X. Keep the validated 2X freshness bound unchanged.
        const auto receipt_window=divisor<=2?3*p:(std::int64_t(divisor)+1)*p+p/4;
        if(!head.source_due || !head.ready || head.ready>head.entered ||
            head.entered>now || now-head.entered>receipt_window ||
            age>4*p || !fresh) {clear();return 0;}
        if(advance_stuck_ && age>advance_start_age_+p/2)advance_stuck_=false;
        if(cushion_>0) {
            // Reset the decay timer only when a frame actually dipped into the
            // active top cushion tier (below base_target + cushion_ - p).
            // Decay asymmetrically: shed 2P quickly (3s) once deep spikes ease,
            // and hold the 1P shield for 5s (> 4s escalation cooldown) to bridge
            // back-to-back head turns without lingering ATW pose latency.
            const auto tier_floor=base_target+std::max<std::int64_t>(0,cushion_-p);
            const auto decay_window=cushion_>p?3'000'000'000LL:5'000'000'000LL;
            if(age<tier_floor) {
                clean_since_=0;
            } else if(!clean_since_) {
                clean_since_=now;
            } else if(now-clean_since_>=decay_window) {
                cushion_=std::max<std::int64_t>(0,cushion_-p);
                advanced_=std::min(advanced_,base_target+cushion_);
                advance_stuck_=false;
                clean_since_=cushion_>0?now:0;
                clear();
            }
        }
        const auto target=base_target+cushion_;
        const auto cushion_slots=static_cast<std::size_t>(std::max<std::int64_t>(0,cushion_/p));
        const auto max_pending=std::min<std::size_t>(divisor+cushion_slots,kIndependentOutputCredits-1);
        if(cushion_>0 && !advance_stuck_ && advanced_<target && pending<max_pending && age<target-p/4) {
            first_=minimum_=last_=0;progress_=0;heads_=0;
            if(head.source_due<=cooldown_due_) {
                advance_first_=advance_max_=advance_last_=0;advance_progress_=0;advance_heads_=0;
                return 0;
            }
            if(!advance_first_ || head.entered-advance_last_>std::int64_t(divisor)*p*2) {
                advance_first_=head.entered;advance_max_=age;advance_progress_=0;advance_heads_=0;
            }
            advance_max_=std::max(advance_max_,age);advance_last_=head.entered;
            if(++advance_heads_<3)return 0;
            const auto elapsed_adv=head.entered-advance_first_;
            const bool full_rate=elapsed_adv>0 && advance_progress_*std::uint64_t(p)*100>=std::uint64_t(elapsed_adv)*90;
            // If advancing ~1 refresh in this epoch still did not raise
            // observed age by at least P/4, age is capped/stuck: stop advancing.
            if(full_rate && advanced_>=p*3/4 && advance_max_<=advance_start_age_+p/4) {
                advance_stuck_=true;advanced_=target;clear();return 0;
            }
            const auto epoch_age=advance_max_;
            const auto step=full_rate?std::min({p/2,target-advance_max_,target-advanced_}):0;
            clear();
            if(step>0) {
                if(!advanced_)advance_start_age_=epoch_age;
                advanced_+=step;
                cooldown_due_=head.source_due+2*std::int64_t(divisor)*p;
                return -step;
            }
            return 0;
        }
        advance_first_=advance_max_=advance_last_=0;advance_progress_=0;advance_heads_=0;
        // While a jitter cushion is active, widen the upper trim deadband to
        // +P/2 so ordinary source jitter does not shave the cushion back down
        // before it is needed; 0-cushion flights keep the original +P/4 band.
        // Also require actual copy-ready residence (head.entered - head.ready)
        // above copy_floor so blocking xrEndFrame runtimes (e.g. VDXR) cannot
        // let synthesis-ready age trick trimming into starving the consumer,
        // and bleed surplus smoothly (<= min(2 ms, P/6) per step) instead of
        // injecting a single +1P game-frame hitch when cushion decays.
        const auto trim_band=cushion_>0?p/2:p/4;
        const auto copy_floor=std::min(base_target,p*3/4);
        if(!pending || head.source_due<=cooldown_due_ || age<=target+trim_band || copy_age<=copy_floor) {clear();return 0;}
        if(!first_ || head.entered-last_>std::int64_t(divisor)*p*2) {
            clear();first_=head.entered;minimum_=age;copy_minimum_=copy_age;
        }
        minimum_=std::min(minimum_,age);copy_minimum_=std::min(copy_minimum_,copy_age);last_=head.entered;
        if(++heads_<3)return 0;
        const auto elapsed_heads=head.entered-first_;
        const bool full_rate=elapsed_heads>0 && progress_*std::uint64_t(p)*100>=std::uint64_t(elapsed_heads)*90;
        const auto max_trim_step=std::min<std::int64_t>(2'000'000,p/6);
        const auto copy_slack=std::max<std::int64_t>(0,copy_minimum_-copy_floor);
        const auto step=full_rate?std::min({max_trim_step,minimum_-target,copy_slack}):std::int64_t{};
        clear();
        if(step>0)cooldown_due_=head.source_due+2*std::int64_t(divisor)*p;
        return std::max(std::int64_t{},step);
    }
};
// Consume surplus output ownership by postponing future source appointments,
// never by accelerating native End or discarding rendered images. Qualification
// survives isolated empty-ready/idle samples. Split AER and optical batches may
// have one completed FIFO head while their peer is in native End:
// a quarter-refresh hysteresis band distinguishes extra age from steady jitter.
class IndependentSourcePhase {
    std::int64_t period_{},last_{},trimmed_{};
    std::uint64_t delivered_{},expired_{},idle_{},starved_{},severe_starved_{};
    IndependentRecoveryWindow recovery_;
    IndependentPhaseAcquisition acquisition_;
    bool split_aer_{},one_recovering_{},stereo_mode_{};
    bool paired_head_mode_{};
    unsigned stereo_divisor_{};
    std::int64_t last_head_{};
    unsigned binding_phase_samples_{};
    bool binding_recovering_{};
public:
    void reset() noexcept {*this={};}
    std::int64_t trimmed() const noexcept {return trimmed_;}
    std::int64_t cushion() const noexcept {return acquisition_.cushion();}
    std::int64_t observe(std::int64_t now,std::int64_t physical,unsigned divisor,
        std::size_t ready,std::int64_t residence,std::uint64_t delivered,
        std::uint64_t expired,std::uint64_t idle,bool split_aer=false,
        const IndependentPairHead* head=nullptr,bool stereo_recovery=false,
        std::uint64_t starved=0,std::size_t pending=0,
        std::uint64_t severe_starved=~std::uint64_t{0}) noexcept {
        if((divisor<1 || divisor>6) || physical<2'000'000 || physical>50'000'000 || now<=0){reset();return 0;}
        const auto eff_severe=severe_starved==~std::uint64_t{0}?starved:severe_starved;
        const bool paired=head && divisor==2 && !split_aer && !stereo_recovery;
        const bool stereo=stereo_recovery && divisor>=2 && !split_aer && !paired;
        const bool one_ready=split_aer || stereo;
        const auto period_diff=period_>physical?period_-physical:physical-period_;
        if(!period_ || period_diff>physical/20 || split_aer_!=split_aer || paired_head_mode_!=paired || stereo_mode_!=stereo ||
            (stereo && stereo_divisor_!=divisor) ||
            delivered<delivered_ || expired<expired_ || idle<idle_ || starved<starved_ || eff_severe<severe_starved_) {
            reset();period_=physical;split_aer_=split_aer;
            paired_head_mode_=paired;stereo_mode_=stereo;stereo_divisor_=stereo?divisor:0;
            if(paired)last_head_=head->entered;
        } else {
            period_=physical;
        }
        if(last_ && now<=last_)return 0;
        const auto elapsed=last_?now-last_:0;last_=now;
        const auto fresh=delivered-delivered_;
        const auto lost=expired-expired_;
        const bool missed=lost || idle!=idle_;
        const bool starved_now=starved!=starved_;
        const bool severe_starved_now=eff_severe!=severe_starved_;
        delivered_=delivered;expired_=expired;idle_=idle;starved_=starved;severe_starved_=eff_severe;
        if(stereo && head) {
            const auto step=acquisition_.observe(now,physical,divisor,*head,fresh,missed,starved_now,elapsed,pending,severe_starved_now);
            if(step>0)trimmed_+=step;
            return step;
        }
        const bool healthy=recovery_.observe(now,physical,fresh-std::min(fresh,lost),
            stereo?125'000'000:500'000'000);
        const bool stable=healthy && fresh && !missed && elapsed && elapsed<=physical*8;
        if(!stable || !paired || head->binding_wait<0) {
            binding_phase_samples_=0;
            binding_recovering_=false;
        }
        auto target=physical/2+2'000'000;
        if(paired) {
            // Sampling the queue from the next app Wait misses a head that
            // has already left for SteamVR. Count each successful head once.
            // The following real necessarily occupies a later refresh.
            if(head->entered<=last_head_ || head->entered>now || now-head->entered>physical*3 ||
                head->ready<=0)return 0;
            last_head_=head->entered;
            residence=head->entered-head->ready;
            target=std::min<std::int64_t>(1'000'000,physical/8);
            if(head->binding_wait>=0) {
                // The final fence describes work dispatched only AFTER the
                // preceding native End. Its proximity to this End hides a
                // ready source waiting behind the previous frame. The
                // midpoint can also spend a refresh on the binding context
                // before its own native End. Its real peer has a separate slot.
                target=std::min<std::int64_t>(1'000'000,physical/6);
                const auto after_copy=head->copy_queued>0 ? head->entered-head->copy_queued : 0;
                const auto copy_guard=std::min<std::int64_t>(3'000'000,physical/3);
                const bool late_slot=head->source_due>0 && head->entered-head->source_due>=physical*3/4 &&
                    after_copy>=physical*3/4;
                // A source adjustment can move the rounded due slot before the
                // queued copy's lead has drained. Once armed, keep sampling the
                // lead to the actual End and leave the copy a submission guard.
                residence=std::max(head->binding_wait,after_copy-copy_guard+target);
                const bool next_band=binding_recovering_ ? residence<=target :
                    head->binding_wait>=physical/2 || late_slot;
                binding_phase_samples_=stable && next_band ? binding_phase_samples_+1 : 0;
                // Confirm that recovery has settled through a longer run
                // of short holds, without moving a source for a short sample.
                const auto confirmations=binding_recovering_ ? 6U : 3U;
                if(binding_phase_samples_==confirmations) {
                    binding_recovering_=!binding_recovering_;
                    binding_phase_samples_=0;
                }
                if(!binding_recovering_)return 0;
            }
        }
        if(one_ready) {
            // A real native output can already own the other prepared image;
            // requiring two remaining FIFO entries then preserves an extra
            // physical slot. Arm only above clear excess age, finish at the
            // old target, and stay idle inside the band after settling.
            if(missed || elapsed>physical*8 || residence<=target)one_recovering_=false;
            if(healthy && fresh && !missed && elapsed && elapsed<=physical*8 &&
                ready && residence>target+physical/4)one_recovering_=true;
        }
        if(!stable ||
            (!paired && ready<(one_ready?1U:2U)) || residence<=target || (one_ready&&!one_recovering_))return 0;
        // Optical stereo:24ms/second,500us per source after125ms of progress.
        // Other paths retain8ms/second,200us and500ms. Closed-loop ownership
        // and residence end recovery; a lifetime one-P cap cannot recover a
        // second menu transient. No accumulated catch-up step after a veto.
        const auto step=std::min({elapsed*(stereo?24:8)/1000,
            std::int64_t{stereo?500'000:200'000},residence-target});
        trimmed_+=step;return step;
    }
};
// Automatic final-delivery allowance, not a generator sleep. Deadline losses
// earn margin quickly; only successful, comfortably early deliveries can retire
// it. Counting delivered frames alone cannot distinguish spare time from a
// provider failure, priming, or a runtime that no longer wants to render.
inline constexpr unsigned kIndependentMaximumReserveFrames=4;
class IndependentDeliveryReserve {
    std::int64_t reserve_{},refill_{},peak_{},limit_{};
    std::int64_t last_delivery_{};
    IndependentRecoveryWindow recovery_;
    unsigned late_{},window_{};
    bool accelerated_{};
    std::int64_t source_due_{},source_period_{};
    std::int64_t delivery_peak_{},delivery_source_due_{},delivery_source_period_{};
    unsigned delivery_late_{},delivery_window_{};
    bool fine_grained_{};
    void unstable() noexcept {last_delivery_=0;recovery_.reset();}
public:
    void set_limit(std::int64_t limit) noexcept {
        limit=std::max(std::int64_t{},limit);
        if(limit<reserve_) {
            refill_=std::max(std::int64_t{},refill_-(reserve_-limit));
            reserve_=limit;
        }
        limit_=limit;
        if(!limit_){*this={};}
    }
    std::int64_t reserve() const noexcept {return reserve_;}
    std::int64_t take_refill() noexcept {auto n=refill_;refill_=0;return n;}
    void interrupted() noexcept {
        unstable();late_=window_=0;peak_=0;
        delivery_late_=delivery_window_=0;delivery_peak_=0;
    }
    void observe(std::int64_t available,std::int64_t expected,std::int64_t period,
                 unsigned threshold=2,bool fine_grained=false) noexcept {
        if(!limit_ || period<=0 || !expected)return;
        if(fine_grained_!=fine_grained) {
            fine_grained_=fine_grained;
            interrupted();
        }
        const auto late=available-expected;
        // Loading or a disconnected runtime is not evidence for a larger
        // buffer. Keep the established margin instead of suddenly dropping it.
        if(late>period*8){interrupted();return;}
        if(late>period/2) {
            unstable();peak_=std::max(peak_,late);++late_;
            if(late_>=std::max(threshold,2U)) {
                // The final consumer already tolerates half a refresh. On
                // the native D3D11 OSR pair, cover the excess plus a small
                // guard instead of retaining another whole refresh of age.
                const auto extra=fine_grained ? peak_-period/2+std::min<std::int64_t>(1'000'000,period/8)
                                              : ((peak_+period/2)/period)*period;
                const auto next=std::min(limit_,reserve_+extra);
                refill_+=std::max(std::int64_t{},next-reserve_);reserve_=next;
                late_=window_=0;peak_=0;
            }
        }
        if(++window_>=32){late_=window_=0;peak_=0;}
    }
    bool observe_source(std::int64_t available,std::int64_t due,std::int64_t period,
        const IndependentRecoveryTiming& timing,bool fine_grained=false) noexcept {
        if(!timing.accelerated){observe(available,due+reserve_,period,2U,fine_grained);return true;}
        if(!due || period<=0)return false;
        const auto first=due-std::clamp(timing.scheduled_offset,std::int64_t{},5*period);
        if(source_period_!=period){source_period_=period;source_due_=0;late_=window_=0;peak_=0;}
        if(first<=source_due_)return false;
        source_due_=first;
        if(timing.source_queued && !timing.source_overlap_only) {
            // One overrun and the work queued behind it are one disturbance.
            // Keep real expiry strict; do not turn that backlog into tolerance.
            late_=window_=0;peak_=0;return false;
        }
        // Normal GPU overlap is steady state at 3X/4X under load. Reject a brief
        // 1-2 source disturbance while still letting sustained overlap lateness
        // earn bounded reserve promptly instead of dropping 12+ frames first.
        observe(available,first+reserve_,period,timing.source_overlap_only?3U:2U,fine_grained);return true;
    }
    bool observe_delivery_expiry(std::int64_t prepared,std::int64_t due,std::int64_t period,
        const IndependentRecoveryTiming& timing) noexcept {
        if(!limit_ || period<=0 || !due || !prepared)return false;
        const auto first=timing.accelerated?due-std::clamp(timing.scheduled_offset,std::int64_t{},5*period):due;
        if(delivery_source_period_!=period) {
            delivery_source_period_=period;delivery_source_due_=0;
            delivery_late_=delivery_window_=0;delivery_peak_=0;
        }
        if(first<=delivery_source_due_)return false;
        delivery_source_due_=first;
        if(timing.accelerated && timing.source_queued && !timing.source_overlap_only) {
            delivery_late_=delivery_window_=0;delivery_peak_=0;return false;
        }
        const auto late=prepared-(due+reserve_);
        if(late>period*8){unstable();delivery_late_=delivery_window_=0;delivery_peak_=0;return false;}
        if(late>period/2) {
            unstable();delivery_peak_=std::max(delivery_peak_,late);++delivery_late_;
            if(delivery_late_>=4U) {
                const auto missed=(delivery_peak_+period/2)/period;
                const auto next=std::min(limit_,reserve_+missed*period);
                refill_+=std::max(std::int64_t{},next-reserve_);reserve_=next;
                late_=window_=0;peak_=0;
                delivery_late_=delivery_window_=0;delivery_peak_=0;
                return true;
            }
        }
        if(++delivery_window_>=32){delivery_late_=delivery_window_=0;delivery_peak_=0;}
        return false;
    }
    void delivered(std::int64_t ready,std::int64_t expected,
                   std::int64_t entered,std::int64_t period,bool accelerated=false) noexcept {
        if(!limit_ || period<=0 || !ready || !expected || !entered)return;
        if(accelerated_!=accelerated){unstable();accelerated_=accelerated;}
        const auto slack=expected-ready;
        const bool spare=slack>=period/2 && entered<=expected+period/4;
        const auto previous=last_delivery_;last_delivery_=entered;
        const bool healthy=recovery_.observe(entered,period,spare?1:0,accelerated?125'000'000:500'000'000);
        if(!healthy || !spare || !previous || entered<=previous || entered-previous>period*8)return;
        delivery_late_=delivery_window_=0;delivery_peak_=0;
        // Retire margin promptly once actual native deliveries prove spare
        // readiness. The current frame still vetoes unsafe cuts. In particular
        // this stops before shrinking tolerance underneath a queued late frame;
        // source-phase recovery must remove that age first.
        const auto step=std::min({(entered-previous)*(accelerated?24:8)/1000,
            std::int64_t{accelerated?500'000:200'000},slack-period/2});
        reserve_=std::max(std::int64_t{},reserve_-std::max(std::int64_t{},step));
    }
};
inline std::int64_t independent_queue_residence(std::int64_t entered,std::int64_t ready,
    std::int64_t period,std::int64_t scheduled_offset=0) noexcept {
    const auto age=std::max(std::int64_t{},entered-ready);
    return std::clamp(age-std::clamp(scheduled_offset,std::int64_t{},period*5),
        std::int64_t{},period*4);
}
// A binding-queue write that straddles a gap in accepted native delivery is
// evidence of an interruption. Its eventual completion can make several
// already queued outputs appear late together.
inline bool independent_copy_interrupted(std::int64_t last_handoff,std::int64_t resumed,
    std::int64_t submitted,std::int64_t completed,std::int64_t period) noexcept {
    return last_handoff>0 && period>0 && resumed-last_handoff>2*period &&
        submitted>0 && submitted<=last_handoff && (!completed || completed-last_handoff>2*period);
}
inline bool independent_expired(std::int64_t due,std::int64_t now,std::int64_t allowance,std::int64_t period) noexcept {
    // Due identifies a nominal physical slot. Test the current decision time,
    // never a future window end: that could reject an image before it is due.
    return due>0 && now>due+std::max(std::int64_t{},allowance)+period/2;
}
// An empty-queue replay cutoff is not the latest safe fresh-image handoff.
// Guided images already copied/queued inside the same native window remain
// eligible until 300us before its end; the existing End guard stays at 250us.
inline std::int64_t independent_readiness_deadline(std::int64_t window,bool guided) noexcept {
    return window-(guided?300'000:1'250'000);
}
// When phase-locked to a physical VSync anchor (e.g. SteamVR, target ~
// vsync - 2ms), waiting until window - 1.25ms (+7.6ms after VSync) pushes an
// empty-queue heartbeat replay past compositor_render_start (+6.7ms) and past
// the next cycle's P/2 + lead floor, halving replay cadence and triggering
// multi-frame reprojection. Bound the empty-queue wait inside both margins.
inline std::int64_t independent_physical_replay_cutoff(std::int64_t granted,
    std::int64_t target,std::int64_t physical,std::int64_t lead,
    std::int64_t cutoff) noexcept {
    if(physical<2'000'000 || target<=0)return cutoff;
    const auto safe=target+physical/2-lead-500'000;
    return std::min(cutoff,std::max(granted,safe));
}
inline std::int64_t independent_window_end(std::int64_t returned,std::int64_t predicted,std::int64_t period) noexcept {
    // Some runtimes predict several periods ahead. Never turn that pose
    // horizon into additional buffering; use at most the current refresh.
    return predicted>0?std::min(predicted,returned+period):returned+period;
}
// Freeze the first output slot before generation, on the observed native grid.
// Rounding identifies a real slot; it never sleeps or advances a stale source.
inline std::int64_t independent_first_deadline(std::int64_t source,std::int64_t period,std::int64_t cycle) noexcept {
    const auto earliest=source+period;
    if(!cycle || period<=0)return earliest;
    const auto delta=earliest-cycle;
    const auto slots=delta>=0?(delta+period-1)/period:delta/period;
    return cycle+slots*period;
}
// Independent rounding can assign a new head the preceding batch's tail slot.
// These are expiry slots only: the native consumer never waits on them.
class IndependentBatchDeadlines {
    std::int64_t period_{},next_{};
public:
    std::int64_t claim(std::int64_t candidate,std::int64_t period,unsigned outputs) noexcept {
        if(candidate<=0 || period<=0){reset();return candidate;}
        if(period_!=period){reset();period_=period;}
        const auto first=std::max(candidate,next_);
        next_=first+std::clamp(outputs,1U,6U)*period;
        return first;
    }
    void reset() noexcept {*this={};}
};
// Final-consumer clock only. Native period + one seeded phase form an absolute
// grid. Native entry work never changes the next appointment. A blocking Wait
// already supplies pacing; an immediately returning Wait uses this grid.
class IndependentDeliveryClock {
    std::int64_t period_{},target_{},last_handoff_{};
    std::int64_t paired_earliest_{};
    std::int64_t minimum_next_{};
    std::int64_t wait_anchor_{},wait_anchor_at_{},wait_anchor_period_{};
    std::int64_t wait_block_last_{},wait_cooldown_until_{};
    unsigned wait_block_count_{};
    bool delivered_{};
public:
    std::int64_t claim(std::int64_t now,std::int64_t period,bool distinct_prediction=true) noexcept {
        period=std::clamp<std::int64_t>(period,2'000'000,50'000'000);
        if(period_!=period || !target_){
            period_=period;target_=now;last_handoff_=paired_earliest_=minimum_next_=0;
            wait_anchor_=wait_anchor_at_=wait_anchor_period_=wait_block_last_=wait_cooldown_until_=0;wait_block_count_=0;
            delivered_=false;
        }
        if(!distinct_prediction)paired_earliest_=0;
        // Skip whole missed appointments, never manufacture a catch-up burst.
        if(now>target_+period_/2)target_+=((now-target_+period_/2)/period_)*period_;
        if(last_handoff_ && !paired_earliest_ && !minimum_next_ && target_<last_handoff_+period_/2+lead())target_+=period_;
        return target_;
    }
    std::int64_t target() const noexcept {return target_;}
    std::int64_t lead() const noexcept {return std::min<std::int64_t>(300'000,period_/8);}
    std::int64_t entry(std::int64_t now,bool use_grid=true,bool optical_spacing=true) const noexcept {
        return std::max({paired_earliest_,optical_spacing?minimum_next_:0,
            use_grid?std::max(now,target_-lead()):now});
    }
    std::int64_t entry_in_window(std::int64_t now,bool use_grid,std::int64_t cutoff) const noexcept {
        const auto spaced=entry(now,use_grid);
        const auto original=entry(now,use_grid,false);
        // Spacing alone must never buy another native refresh. Retain the
        // original eligible handoff when its current window is too short.
        return spaced>=cutoff && original<cutoff?original:spaced;
    }
    bool delivered() const noexcept {return delivered_;}
    // Keep the delivery grid phase-locked to the headset's physical VSync
    // anchor when available (e.g. SteamVR). Without this, crystal drift
    // (~20us/s) or a post-VSync seed places EndFrame right after VSync
    // (wgp/nfr ~ -10.5ms), where SteamVR's D3D11 compositor holds swapchain
    // images until compositor_render_start (~17ms) and triggers perpetual
    // deadline expirations. Slew smoothly into the safe pre-VSync window.
    std::int64_t sync_physical_clock(std::int64_t vsync_at,std::int64_t period) noexcept {
        if(!delivered_ || !target_ || vsync_at<=0 || period<2'000'000 || period>50'000'000)return 0;
        period=std::clamp<std::int64_t>(period,2'000'000,50'000'000);
        const auto anchor_lead=std::min<std::int64_t>(4'500'000,period*2/5);
        const auto anchor=vsync_at-anchor_lead;
        auto rem=(target_-anchor)%period;
        if(rem>period/2)rem-=period;
        else if(rem<=-period/2)rem+=period;
        constexpr std::int64_t deadband=100'000;
        if(rem>=-deadband && rem<=deadband)return 0;
        const auto max_step=std::min<std::int64_t>(150'000,period/64);
        const auto step=std::clamp(-rem,-max_step,max_step);
        if(step<0 && last_handoff_) {
            const auto floor=last_handoff_+period/2+lead();
            if(target_+step<floor)return 0;
        }
        target_+=step;
        return step;
    }
    // On runtimes without an OpenVR physical VSync anchor (e.g. VirtualDesktopXR),
    // crystal drift or dynamic latency adjustments can walk the open-loop grid
    // onto the runtime's frame-start tick, causing prefetched xrWaitFrame calls
    // to alternate between 0ms and 1-4ms blocking and straddling the runtime's
    // compositor pickup edge. Latch the outer edge of blocking wakeups (debounced
    // across 3 samples within 1s, with a post-slew settle cooldown) and slew
    // target_ smoothly past it into the non-blocking post-tick window.
    void observe_wait_boundary(std::int64_t wait_enter,std::int64_t wait_leave,std::int64_t period) noexcept {
        if(!delivered_ || period<2'000'000 || period>50'000'000 || wait_enter<=0 || wait_leave<=wait_enter)return;
        const auto wait_cost=wait_leave-wait_enter;
        if(wait_cost<750'000 || wait_cost>=period/2)return;
        if(!wait_anchor_ && wait_cooldown_until_>0 && wait_leave<wait_cooldown_until_)return;
        if(!wait_block_last_ || wait_leave<wait_block_last_ || wait_leave-wait_block_last_>1'000'000'000LL) {
            wait_block_last_=wait_leave;wait_block_count_=1;return;
        }
        wait_block_last_=wait_leave;
        if(++wait_block_count_<3)return;
        if(!wait_anchor_ || wait_anchor_period_!=period || wait_leave-wait_anchor_at_>2'000'000'000LL) {
            wait_anchor_=wait_leave;wait_anchor_at_=wait_leave;wait_anchor_period_=period;
            return;
        }
        // Only push the latched edge forward so jitter within the blocking band
        // cannot pull the slew target backward before we clear the outer edge.
        auto ahead=(wait_leave-wait_anchor_)%period;
        if(ahead>period*3/4)ahead-=period;
        else if(ahead<=-period/4)ahead+=period;
        if(ahead>0) {
            wait_anchor_=wait_leave;wait_anchor_at_=wait_leave;
        }
    }
    std::int64_t sync_wait_boundary(std::int64_t now,std::int64_t period) noexcept {
        if(!delivered_ || !target_ || !wait_anchor_ || period<2'000'000 || period>50'000'000)return 0;
        period=std::clamp<std::int64_t>(period,2'000'000,50'000'000);
        if(wait_anchor_period_!=period || (now>0 && now-wait_anchor_at_>2'000'000'000LL)) {
            wait_anchor_=wait_anchor_at_=wait_anchor_period_=0;
            wait_block_count_=0;wait_block_last_=0;
            return 0;
        }
        const auto post_margin=std::min<std::int64_t>(500'000,period/24);
        const auto anchor=wait_anchor_+post_margin;
        auto rem=(anchor-target_)%period;
        if(rem>period*3/4)rem-=period;
        else if(rem<=-period/4)rem+=period;
        constexpr std::int64_t deadband=100'000;
        if(rem<=deadband) {
            wait_anchor_=wait_anchor_at_=wait_anchor_period_=0;
            wait_block_count_=0;wait_block_last_=0;
            if(now>0)wait_cooldown_until_=now+1'500'000'000LL;
            return 0;
        }
        const auto max_step=std::min<std::int64_t>(100'000,period/128);
        const auto step=std::min(rem,max_step);
        target_+=step;
        return step;
    }
    void finish(std::int64_t handoff=0,bool pair_head=false,bool protect_spacing=false) noexcept {
        // The first real handoff seeds phase once, including after loading.
        if(handoff) {
            if(!delivered_)target_=handoff;
            last_handoff_=handoff;delivered_=true;
        }
        target_+=period_;
        // A late first synthetic can leave its real less than half a refresh
        // away. Keep the next distinct native slot and its minimum spacing.
        // The following appointment stays on the physical grid.
        paired_earliest_=pair_head && handoff && target_-lead()<handoff+period_/2
            ? handoff+period_/2 : 0;
        // A prefetched blocking Wait may complete before the preceding End.
        // Optical output spacing must follow that actual End, independent of
        // whether our absolute grid predicts a short interval.
        minimum_next_=protect_spacing && handoff?handoff+period_/2:0;
    }
    // Keep the fallback clock anchored to actual serial blocking handoffs so a
    // later transition into non-blocking fallback never lands on a stale target.
    void reanchor(std::int64_t handoff,bool protect_spacing=false) noexcept {
        if(!handoff)return;
        target_=handoff+period_;
        last_handoff_=handoff;
        delivered_=true;
        paired_earliest_=0;
        minimum_next_=protect_spacing?handoff+period_/2:0;
    }
};
// Filter small sub-refresh jitter in (predictedDisplayTime - wait_leave) when
// Independent pacing seeds virtual application predictions. Alternating 0ms vs
// 1-4ms xrWaitFrame blocks (e.g. VDXR) would otherwise inject +/-3-4ms sawtooth
// jitter into app xrLocateViews() timestamps while genuine multi-frame jumps
// (> period, e.g. pause/recenter) still snap immediately.
inline std::int64_t smooth_independent_anchor_offset(
    std::int64_t current,std::int64_t raw,std::int64_t period,bool seeded) noexcept {
    if(!seeded || period<=0)return raw;
    const auto diff=raw-current;
    const auto abs_diff=diff>=0?diff:-diff;
    if(abs_diff>period)return raw;
    return current+diff/8;
}
// Detect runtime-side half-rate / reprojection throttling across all OpenXR
// runtimes:
//   1. Period-doubling (StrandXR Auto-Gear, SteamVR Motion Smoothing, VDXR SSW,
//      Pimax Smart Smoothing): sustained predictedDisplayPeriod >= 1.75 * P_base.
//   2. DisplayTime-doubling with fixed predictedDisplayPeriod (Meta Horizon
//      Link Auto-ASW): sustained predictedDisplayTime(N) - (N-1) >= 1.75 * P_base
//      (bounded < 4 * P_base so pauses/hitches never false-trigger).
// Protects OFXR's internal clock estimators by returning P_base while active.
class RuntimeHalfRateDetector {
    std::int64_t base_period_{};
    std::int64_t prev_display_time_{};
    unsigned period_half_streak_{};
    unsigned delta_half_streak_{};
    unsigned full_rate_streak_{};
    bool active_{};
    bool period_doubled_{};
public:
    struct Observation {
        std::int64_t effective_period{};
        std::int64_t display_delta{};
        bool active{};
        bool transitioned{};
    };
    Observation observe(std::int64_t raw_period,std::int64_t display_time,bool fresh_cycle=true) noexcept {
        raw_period=std::clamp<std::int64_t>(raw_period,2'000'000,50'000'000);
        if(!base_period_) {
            base_period_=raw_period;
        } else if(raw_period<base_period_*9/10) {
            base_period_=raw_period;
        }
        std::int64_t display_delta{};
        if(fresh_cycle && prev_display_time_>0 && display_time>prev_display_time_)
            display_delta=display_time-prev_display_time_;
        if(fresh_cycle && display_time>0)prev_display_time_=display_time;
        const auto threshold=base_period_*7/4;
        const bool raw_period_half=raw_period>=threshold;
        const bool raw_delta_half=display_delta>=threshold && display_delta<base_period_*4;
        const bool was_active=active_;
        if(raw_period_half) {
            full_rate_streak_=0;
            if(++period_half_streak_>=2) {
                period_doubled_=true;
                active_=true;
            }
        } else {
            period_half_streak_=0;
        }
        if(raw_delta_half) {
            full_rate_streak_=0;
            if(++delta_half_streak_>=3) {
                active_=true;
            }
        } else if(fresh_cycle && display_delta>0) {
            delta_half_streak_=0;
        }
        if(!raw_period_half && !raw_delta_half && fresh_cycle && active_) {
            if(period_doubled_) {
                if(!display_delta || display_delta<threshold) {
                    if(++full_rate_streak_>=2) {active_=false;period_doubled_=false;full_rate_streak_=0;}
                }
            } else if(display_delta>0 && display_delta<threshold) {
                if(++full_rate_streak_>=3) {active_=false;full_rate_streak_=0;}
            }
        }
        return {active_?base_period_:raw_period,display_delta,active_,active_!=was_active};
    }
    [[nodiscard]] bool active() const noexcept {return active_;}
    [[nodiscard]] std::int64_t base_period() const noexcept {return base_period_;}
    void reset() noexcept {*this={};}
};
// At a source appointment, allow one outstanding batch plus earned reserve.
// The new source will add the next batch; allocated capacity is never a target.
inline std::int64_t independent_recovery_delay(unsigned work,unsigned divisor,
                                               std::int64_t period,std::int64_t reserve) noexcept {
    const auto baseline=std::clamp(divisor,1U,6U);
    const auto excess=static_cast<std::int64_t>(work)-baseline;
    return std::max(std::int64_t{},excess*period-std::max(std::int64_t{},reserve));
}
inline constexpr unsigned kIndependentSourceSlots=12; // lazy GPU backing
inline constexpr unsigned kIndependentQueuedSources=6;
// Admission BEFORE the next app render: one older GPU batch may overlap
// the source being rendered. Ready outputs awaiting XR are not GPU work.
inline constexpr unsigned kIndependentGpuBatches=2;
inline bool independent_source_budget_available(std::size_t sources,bool submitting,
    std::size_t completions,bool completing,unsigned extra_batches=0) noexcept {
    return sources+unsigned(submitting)+completions+unsigned(completing)<kIndependentGpuBatches+extra_batches;
}
// Bound work BEFORE rendering, including already-ready output ownership. Two
// source batches cover generation/native overlap; only measured availability
// jitter earns extra credits. Allocated storage is not a latency target.
inline bool independent_delivery_budget_available(std::size_t gpu_batches,
    std::size_t outputs,std::size_t native_pending,unsigned divisor,
    std::int64_t reserve,std::int64_t period) noexcept {
    const auto factor=std::clamp(divisor,1U,6U);
    const auto extra=period>0 ? std::clamp<std::int64_t>(
        (std::max<std::int64_t>(0,reserve)+period-1)/period,0,kIndependentMaximumReserveFrames) : 0;
    const auto used=gpu_batches*factor+outputs+native_pending;
    return used+factor<=2*factor+static_cast<std::size_t>(extra);
}
// Prevents pipelined games (e.g. UEVR when source-budget admission blocks Wait)
// from locating views/spaces at a displayTime earlier than an already-completed
// EndFrame. On runtimes with historical pose rings (StrandXR) this prevents
// snapping back to an older cached tracking packet; on velocity-extrapolating
// runtimes (SteamVR, VDXR, Pimax, Meta Link) it prevents backwards pose wobble.
class IndependentLocateTimeGuard {
    std::int64_t last_wait_time_{};
    std::int64_t period_{};
    std::int64_t last_end_time_{};
    std::int64_t remapped_raw_{};
    std::int64_t remapped_target_{};
    bool has_remap_{};
public:
    void reset() noexcept { *this = {}; }
    void observe_wait(std::int64_t predicted_time, std::int64_t predicted_period) noexcept {
        if (predicted_period > 0) period_ = predicted_period;
        if (predicted_time > last_wait_time_) last_wait_time_ = predicted_time;
    }
    void observe_end(std::int64_t submitted_time) noexcept {
        if (submitted_time <= 0) return;
        // Ignore bogus far-future timestamps that could permanently latch the floor.
        if (last_wait_time_ > 0 && period_ > 0 && submitted_time > last_wait_time_ + period_ * 2)
            return;
        if (submitted_time > last_end_time_) last_end_time_ = submitted_time;
    }
    [[nodiscard]] std::int64_t clamp_locate_views(std::int64_t requested, bool& clamped) noexcept {
        clamped = false;
        if (has_remap_ && requested == remapped_raw_) {
            clamped = true;
            return remapped_target_;
        }
        if (requested <= 0 || last_end_time_ <= 0 || requested >= last_end_time_) {
            has_remap_ = false;
            return requested;
        }
        const auto max_slip = period_ > 0 ? period_ * 4 : std::int64_t{50'000'000};
        if (last_end_time_ - requested > max_slip) return requested;
        const auto target = std::max(last_end_time_, last_wait_time_);
        remapped_raw_ = requested;
        remapped_target_ = target;
        has_remap_ = true;
        clamped = true;
        return target;
    }
    [[nodiscard]] std::int64_t map_locate_space(std::int64_t requested) const noexcept {
        if (has_remap_ && requested == remapped_raw_) return remapped_target_;
        return requested;
    }
    [[nodiscard]] std::int64_t last_end_time() const noexcept { return last_end_time_; }
};
}
