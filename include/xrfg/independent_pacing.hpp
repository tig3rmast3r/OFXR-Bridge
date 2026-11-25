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
        const auto interval=physical*std::clamp(divisor,1U,4U);
        if(interval_!=interval || !next_){interval_=interval;next_=now;}
        if(now>next_+interval/4)next_=now;
        const auto target=std::max(now,next_);next_+=interval;return target;
    }
    void defer_to(std::int64_t at) noexcept {next_=std::max(next_,at+interval_);}
    void postpone(std::int64_t delta) noexcept {if(next_)next_+=std::max(std::int64_t{},delta);}
    void reset() noexcept {*this={};}
};
// Recovery uses a short evidence window, not an unbroken multi-second streak.
// A single observation with no ready image is not proof of lost native cadence.
// Real progress must cover99% of physical slots over each half-second window;
// no progress, a long pause or a changed period invalidates qualification.
class IndependentRecoveryWindow {
    std::int64_t period_{},started_{},last_{};
    std::uint64_t good_{};
    bool qualified_{};
public:
    void reset() noexcept {*this={};}
    bool observe(std::int64_t now,std::int64_t period,std::uint64_t good) noexcept {
        if(period<=0 || now<=0){reset();return false;}
        if(period_!=period || !last_ || now<=last_ || now-last_>period*8) {
            reset();period_=period;started_=last_=now;return false;
        }
        last_=now;good_+=good;
        const auto elapsed=now-started_;
        if(elapsed>=500'000'000) {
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
    std::int64_t binding_wait{-1}; // -1 when not using the ordered D3D11 binding
    std::int64_t copy_queued{},due{};
};
// Consume surplus output ownership by postponing future source appointments,
// never by accelerating native End or discarding rendered images. Qualification
// survives isolated empty-ready/idle samples. Stereo still needs two ready
// outputs. Split AER may have one FIFO head while its peer is in native End:
// a quarter-refresh hysteresis band distinguishes extra age from steady jitter.
class IndependentSourcePhase {
    std::int64_t period_{},last_{},trimmed_{};
    std::uint64_t delivered_{},expired_{},idle_{};
    IndependentRecoveryWindow recovery_;
    bool split_aer_{},aer_recovering_{};
    bool paired_head_mode_{};
    std::int64_t last_head_{};
    unsigned binding_phase_samples_{};
    bool binding_recovering_{};
public:
    void reset() noexcept {*this={};}
    std::int64_t trimmed() const noexcept {return trimmed_;}
    std::int64_t observe(std::int64_t now,std::int64_t physical,unsigned divisor,
        std::size_t ready,std::int64_t residence,std::uint64_t delivered,
        std::uint64_t expired,std::uint64_t idle,bool split_aer=false,
        const IndependentPairHead* head=nullptr) noexcept {
        if((divisor<1 || divisor>4) || physical<2'000'000 || physical>50'000'000 || now<=0){reset();return 0;}
        const bool paired=head && divisor==2 && !split_aer;
        if(period_!=physical || split_aer_!=split_aer || paired_head_mode_!=paired ||
            delivered<delivered_ || expired<expired_ || idle<idle_) {
            reset();period_=physical;split_aer_=split_aer;
            paired_head_mode_=paired;
            if(paired)last_head_=head->entered;
        }
        if(last_ && now<=last_)return 0;
        const auto elapsed=last_?now-last_:0;last_=now;
        const auto fresh=delivered-delivered_;
        const auto lost=expired-expired_;
        const bool missed=lost || idle!=idle_;
        delivered_=delivered;expired_=expired;idle_=idle;
        const bool healthy=recovery_.observe(now,physical,fresh-std::min(fresh,lost));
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
                const bool late_slot=head->due>0 && head->entered-head->due>=physical*3/4 &&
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
        if(split_aer) {
            // A real native output can already own the other prepared image;
            // requiring two remaining FIFO entries then preserves an extra
            // physical slot. Arm only above clear excess age, finish at the
            // old target, and stay idle inside the band after settling.
            if(missed || elapsed>physical*8 || residence<=target)aer_recovering_=false;
            if(healthy && fresh && !missed && elapsed && elapsed<=physical*8 &&
                ready && residence>target+physical/4)aer_recovering_=true;
        }
        if(!stable ||
            (!paired && ready<(split_aer?1U:2U)) || residence<=target || (split_aer&&!aer_recovering_))return 0;
        // At most8ms/second and200us per source. Closed-loop ready ownership
        // and residence end recovery; a lifetime one-P cap cannot recover a
        // second menu transient. No accumulated catch-up step after a veto.
        const auto step=std::min({elapsed*8/1000,std::int64_t{200'000},residence-target});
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
    }
    void observe(std::int64_t available,std::int64_t expected,std::int64_t period,
                 bool fine_grained=false) noexcept {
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
            if(late_>=2) {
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
    void delivered(std::int64_t ready,std::int64_t expected,
                   std::int64_t entered,std::int64_t period) noexcept {
        if(!limit_ || period<=0 || !ready || !expected || !entered)return;
        const auto slack=expected-ready;
        const bool spare=slack>=period/2 && entered<=expected+period/4;
        const auto previous=last_delivery_;last_delivery_=entered;
        const bool healthy=recovery_.observe(entered,period,spare?1:0);
        if(!healthy || !spare || !previous || entered<=previous || entered-previous>period*8)return;
        // Retire margin promptly once actual native deliveries prove spare
        // readiness. The current frame still vetoes unsafe cuts. In particular
        // this stops before shrinking tolerance underneath a queued late frame;
        // source-phase recovery must remove that age first.
        const auto step=std::min({(entered-previous)*8/1000,
            std::int64_t{200'000},slack-period/2});
        reserve_=std::max(std::int64_t{},reserve_-std::max(std::int64_t{},step));
    }
};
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
// Final-consumer clock only. Native period + one seeded phase form an absolute
// grid. Native entry work never changes the next appointment. A blocking Wait
// already supplies pacing; an immediately returning Wait uses this grid.
class IndependentDeliveryClock {
    std::int64_t period_{},target_{},last_handoff_{};
    std::int64_t paired_earliest_{};
    bool delivered_{};
public:
    std::int64_t claim(std::int64_t now,std::int64_t period,bool distinct_prediction=true) noexcept {
        period=std::clamp<std::int64_t>(period,2'000'000,50'000'000);
        if(period_!=period || !target_){period_=period;target_=now;last_handoff_=paired_earliest_=0;delivered_=false;}
        if(!distinct_prediction)paired_earliest_=0;
        // Skip whole missed appointments, never manufacture a catch-up burst.
        if(now>target_+period_/2)target_+=((now-target_+period_/2)/period_)*period_;
        if(last_handoff_ && !paired_earliest_ && target_<last_handoff_+period_/2+lead())target_+=period_;
        return target_;
    }
    std::int64_t target() const noexcept {return target_;}
    std::int64_t lead() const noexcept {return std::min<std::int64_t>(300'000,period_/8);}
    std::int64_t entry(std::int64_t now,bool use_grid=true) const noexcept {
        return std::max(paired_earliest_,use_grid?std::max(now,target_-lead()):now);
    }
    bool delivered() const noexcept {return delivered_;}
    void finish(std::int64_t handoff=0,bool pair_head=false) noexcept {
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
    }
};
// At a source appointment, allow one outstanding batch plus earned reserve.
// The new source will add the next batch; allocated capacity is never a target.
inline std::int64_t independent_recovery_delay(unsigned work,unsigned divisor,
                                               std::int64_t period,std::int64_t reserve) noexcept {
    const auto baseline=std::clamp(divisor,1U,4U);
    const auto excess=static_cast<std::int64_t>(work)-baseline;
    return std::max(std::int64_t{},excess*period-std::max(std::int64_t{},reserve));
}
inline constexpr unsigned kIndependentSourceSlots=12; // lazy GPU backing
inline constexpr unsigned kIndependentQueuedSources=6;
// Admission BEFORE the next app render: one older GPU batch may overlap
// the source being rendered. Ready outputs awaiting XR are not GPU work.
inline constexpr unsigned kIndependentGpuBatches=2;
inline bool independent_source_budget_available(std::size_t sources,bool submitting,
    std::size_t completions,bool completing) noexcept {
    return sources+unsigned(submitting)+completions+unsigned(completing)<kIndependentGpuBatches;
}
// Bound work BEFORE rendering, including already-ready output ownership. Two
// source batches cover generation/native overlap; only measured availability
// jitter earns extra credits. Allocated storage is not a latency target.
inline bool independent_delivery_budget_available(std::size_t gpu_batches,
    std::size_t outputs,std::size_t native_pending,unsigned divisor,
    std::int64_t reserve,std::int64_t period) noexcept {
    const auto factor=std::clamp(divisor,1U,4U);
    const auto extra=period>0 ? std::clamp<std::int64_t>(
        (std::max<std::int64_t>(0,reserve)+period-1)/period,0,kIndependentMaximumReserveFrames) : 0;
    const auto used=gpu_batches*factor+outputs+native_pending;
    return used+factor<=2*factor+static_cast<std::size_t>(extra);
}
inline constexpr unsigned kIndependentOutputCredits=8;
}
