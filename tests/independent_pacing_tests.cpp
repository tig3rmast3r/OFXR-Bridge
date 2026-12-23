#include "xrfg/independent_pacing.hpp"
#include <cstdlib>
#include <cstdio>
#include <array>
#include <deque>
#include <vector>
#define check(condition) do {if(!(condition)){std::fprintf(stderr,"FAIL line %d: %s\n",__LINE__,#condition);std::abort();}}while(false)
#include "independent_spacing_replay.inc"
void automatic_buffer_tests();
void source_phase_tests();
void aer_copy_overlap_tests();
void stereo_recovery_tests();
void batch_deadline_tests();
static void osr_pair_phase_tests() {
 for(const std::int64_t period:{8'333'333LL,11'111'111LL,13'888'889LL}) {
  xrfg::IndependentSourcePhase phase;
  const auto margin=std::min<std::int64_t>(1'000'000,period/8);
  constexpr std::int64_t base=1'000'000'000;
  std::int64_t shift=0;
  std::uint64_t delivered=0;
  auto now=base;
  xrfg::IndependentPairHead head{};
  // At each source appointment the previous pair has already retired. Keep
  // the native S/B slots fixed while the next source gradually starts later.
  for(unsigned pair=0;pair<300;++pair) {
   now+=2*period;delivered+=2;
   head.entered=now-period/4;
   head.ready=head.entered-(period+margin-shift);
   const auto step=phase.observe(now,period,2,0,2*period,delivered,0,0,false,&head);
   check(step>=0 && step<=200'000 && head.ready+step<=head.entered-margin);
   shift+=step;
  }
  check(shift==period && phase.trimmed()==period);
  for(bool tagged:{false,true})for(bool distinct:{false,true}) {
   xrfg::IndependentDeliveryClock grid;
   grid.claim(base,period);grid.finish(base);
   check(grid.claim(base+1,period)==base+period);
   const auto late=base+period+3*period/4;
   grid.finish(late,tagged);
   grid.claim(late+1,period); // before the prefetched Wait is consumed
   const auto target=grid.claim(late+2,period,distinct);
   if(tagged && distinct) {
    check(target==base+2*period);
    const auto real=grid.entry(late+2);
    check(real==late+period/2 && grid.entry(late+2,false)==real);
    check(grid.entry_in_window(late+2,false,real-1)==real); // preserve OSR guard
    grid.finish(real);
    check(grid.claim(real+1,period)==base+3*period);
   } else check(target==base+3*period);
  }
  // A long residence of the real, stale observations, GPU completion after
  // native entry, and missed deliveries cannot earn another adjustment.
  const auto observe=[&](std::uint64_t idle) {
   return phase.observe(now,period,2,3,4*period,delivered,0,idle,false,&head);
  };
  now+=2*period;delivered+=2;check(!observe(0)); // same receipt
  now+=2*period;delivered+=2;
  head={now-4*period,now-6*period};check(!observe(0)); // newly seen but stale
  now+=2*period;delivered+=2;
  head={now-period,now-period/2};check(!observe(0));
  now+=2*period;delivered+=1;
  head={now-period,now-3*period};check(!observe(1));
  // A long run below refresh cannot trim, even with a full reported queue.
  phase.reset();
  for(unsigned n=0;n<300;++n) {
   now+=2*period;++delivered;head={now-period,now-3*period};
   check(!observe(1));
  }
  std::printf("OSR stereo pair: recovered %.3fms with zero pending at source appointments, stable native slots\n",shift/1e6);
 }
}
static void physical_clock_lock_tests() {
 for(const std::int64_t p:{8'333'333LL,11'111'111LL,13'888'889LL}) {
  const auto anchor_lead=std::min<std::int64_t>(4'500'000,p*2/5);
  const auto max_step=std::min<std::int64_t>(150'000,p/64);
  constexpr std::int64_t base=10'000'000'000LL;
  // 1. Bad post-VSync seeds (+0.54ms like pid48192, +1.1ms like pid34392, +5.2ms menu)
  // must smoothly slew into vsync - anchor_lead without violating P/2 + lead.
  for(const std::int64_t seed_offset:{540'000LL,1'100'000LL,5'200'000LL,-3'500'000LL}) {
   xrfg::IndependentDeliveryClock grid;
   const auto seed=base+seed_offset;
   grid.claim(seed,p);grid.finish(seed);
   std::int64_t prev=seed;
   for(int i=1;i<=80;++i) {
    const auto vsync=base+i*p;
    const auto step=grid.sync_physical_clock(vsync,p);
    check(step>=-max_step && step<=max_step);
    const auto t=grid.claim(prev+1,p);
    check(t-prev>=p/2+grid.lead());
    grid.finish(t);
    prev=t;
   }
   auto err=(grid.target()-(base-anchor_lead))%p;
   if(err>p/2)err-=p;
   if(err<=-p/2)err+=p;
   check(err>=-100'000 && err<=100'000);
  }
  // 2. Crystal drift (-232ns/frame = -20.86us/s as measured in pid48192) over
  // 10,000 frames (~111s at 90Hz) must remain phase-locked and never cross VSync.
  xrfg::IndependentDeliveryClock drifted;
  const std::int64_t real_p=p-232;
  drifted.claim(base-anchor_lead,p);drifted.finish(base-anchor_lead);
  std::int64_t latest_vsync=base;
  std::int64_t max_abs_err=0;
  for(int i=1;i<=10'000;++i) {
   const auto true_vsync=base+i*real_p;
   if(i%22==0)latest_vsync=true_vsync; // 250ms cached_vsync_anchor poll
   drifted.sync_physical_clock(latest_vsync,p);
   const auto t=drifted.claim(true_vsync-anchor_lead-1'000'000,p);
   const auto err=t-(true_vsync-anchor_lead);
   max_abs_err=std::max(max_abs_err,err>=0?err:-err);
   drifted.finish(t);
  }
  check(max_abs_err<=200'000);
  // 3. Steam Link / Steam Frame style negative GetTimeSinceLastVsync offsets
  // (-1 to -2 refreshes ahead of wall-clock) folded back by whole periods (or
  // even passed directly in the future) must lock to the identical pre-VSync phase.
  {
   xrfg::IndependentDeliveryClock folded;
   const auto bad_seed=base+1'500'000;
   folded.claim(bad_seed,p);folded.finish(bad_seed);
   std::int64_t prev=bad_seed;
   for(int i=1;i<=80;++i) {
    // Simulate negative seconds (-12.43ms / -22.22ms) -> vsync 1-2 refreshes ahead.
    const auto future_vsync=base+(i+(i%2==0?1:2))*p;
    const auto ahead=future_vsync-(prev+1);
    const auto back_steps=(ahead+p-1)/p;
    const auto wrapped_vsync=future_vsync-back_steps*p;
    check(wrapped_vsync<=prev+1);
    const auto step=folded.sync_physical_clock(wrapped_vsync,p);
    check(step>=-max_step && step<=max_step);
    const auto t=folded.claim(prev+1,p);
    check(t-prev>=p/2+folded.lead());
    folded.finish(t);
    prev=t;
   }
   auto err=(folded.target()-(base-anchor_lead))%p;
   if(err>p/2)err-=p;
   if(err<=-p/2)err+=p;
   check(err>=-100'000 && err<=100'000);
  }
 }
 std::puts("PHYSICAL_CLOCK_LOCK post-VSync recovery, negative-offset Steam Link wrap, and 10k-frame crystal drift lock PASS");
}
static void wait_boundary_phase_lock_tests() {
 for(const std::int64_t p:{6'944'444LL,11'111'111LL,13'888'888LL}) {
  const auto max_step=std::min<std::int64_t>(100'000,p/128);
  const auto post_margin=std::min<std::int64_t>(500'000,p/24);
  constexpr std::int64_t base=20'000'000'000LL;
  // 1. Fewer than 3 blocking samples, sub-threshold (<750us) OS jitter, and
  // blocking-Wait runtimes (>= P/2) must NOT slew the grid.
  {
   xrfg::IndependentDeliveryClock grid;
   grid.claim(base,p);grid.finish(base);
   grid.observe_wait_boundary(base,base+1'500'000,p);
   grid.observe_wait_boundary(base+p,base+p+1'500'000,p);
   check(grid.sync_wait_boundary(base+2*p,p)==0);
   for(int i=1;i<=5;++i)grid.observe_wait_boundary(base+i*p,base+i*p+600'000,p);
   check(grid.sync_wait_boundary(base+6*p,p)==0);
   // Blocking-Wait runtime (>= P/2): ignored even on repeated samples.
   for(int i=1;i<=5;++i)grid.observe_wait_boundary(base+i*p,base+i*p+p*3/4,p);
   check(grid.sync_wait_boundary(base+6*p,p)==0);
  }
  // 2. VDXR-style straddling (alternating 0ms and 1..3.5ms blocking wakeups)
  // must latch the outer edge, slew forward monotonically past tick + margin,
  // and settle cleanly with 0 blocking frames.
  {
   xrfg::IndependentDeliveryClock grid;
   grid.claim(base,p);grid.finish(base);
   const std::int64_t tick_offset=std::min<std::int64_t>(3'200'000,p*3/8);
   std::int64_t prev=base;
   int blocked_after_settle=0;
   for(int i=1;i<=160;++i) {
    const auto step=grid.sync_wait_boundary(prev+p,p);
    check(step>=0 && step<=max_step);
    const auto t=grid.claim(prev+1,p);
    check(t-prev>=p/2+grid.lead());
    const auto tick=base+i*p+tick_offset+(i%3==0?400'000:0);
    // Blocking occurs when t arrives before tick (like VDXR).
    const auto w_enter=t;
    const auto w_leave=(w_enter<tick && (i%2==0 || i<=5))?tick:(w_enter+20'000);
    if(i>90 && w_leave-w_enter>=750'000)++blocked_after_settle;
    grid.observe_wait_boundary(w_enter,w_leave,p);
    grid.finish(t);
    prev=t;
   }
   check(blocked_after_settle==0);
   // Verify target cleared outer tick + post_margin (within deadband + outer jitter).
   const auto outer_tick=base+161*p+tick_offset+400'000;
   auto ahead=(grid.target()-outer_tick)%p;
   if(ahead>p*3/4)ahead-=p;
   else if(ahead<=-p/4)ahead+=p;
   check(ahead>=post_margin-200'000 && ahead<=post_margin+500'000);
  }
  // 2b. Settle resets block count and enforces a 1.5s cooldown against
  // isolated post-slew hits before re-arming only on 3 new hits within 1s.
  {
   xrfg::IndependentDeliveryClock grid;
   grid.claim(base,p);grid.finish(base);
   for(int i=1;i<=3;++i) {
    const auto t=grid.claim(base+(i-1)*p+1,p);
    grid.observe_wait_boundary(t,t+1'500'000,p);
    grid.finish(t);
   }
   std::int64_t at=base+4*p;
   int slews=0;
   for(int i=0;i<100;++i) {
    const auto step=grid.sync_wait_boundary(at,p);
    if(step>0){++slews;at+=p;}
    else break;
   }
   check(slews>0);
   const std::int64_t settled_at=at;
   // Inside 1.5s cooldown: 4 blocking samples must NOT trigger a slew.
   for(int i=1;i<=4;++i) {
    const auto enter=grid.claim(settled_at+i*p,p);
    grid.observe_wait_boundary(enter,enter+1'500'000,p);
    grid.finish(enter);
    check(grid.sync_wait_boundary(enter+p,p)==0);
   }
   // Past 1.5s cooldown: first 2 hits still stay quiet (count was reset),
   // and the 3rd blocking sample within 1s re-arms a bounded positive slew.
   const auto a1=grid.claim(settled_at+2'000'000'000LL,p);
   grid.observe_wait_boundary(a1,a1+1'500'000,p);
   grid.finish(a1);
   check(grid.sync_wait_boundary(a1+p,p)==0);
   const auto a2=grid.claim(a1+1,p);
   grid.observe_wait_boundary(a2,a2+1'500'000,p);
   grid.finish(a2);
   check(grid.sync_wait_boundary(a2+p,p)==0);
   const auto a3=grid.claim(a2+1,p);
   grid.observe_wait_boundary(a3,a3+1'500'000,p);
   grid.finish(a3);
   const auto rearmed=grid.sync_wait_boundary(a3+p,p);
   check(rearmed>0 && rearmed<=max_step);
  }
  // 3. Smooth anchor offset attenuates +/-3.6ms wait-bounce sawtooth while
  // snapping immediately on real multi-frame discontinuities (> P).
  {
   const std::int64_t nominal=48'000'000;
   std::int64_t off=xrfg::smooth_independent_anchor_offset(0,nominal,p,false);
   check(off==nominal);
   std::int64_t max_step_diff=0;
   for(int i=0;i<40;++i) {
    const auto raw=(i%2==0)?nominal:(nominal-3'600'000);
    const auto next=xrfg::smooth_independent_anchor_offset(off,raw,p,true);
    const auto d=next>=off?next-off:off-next;
    max_step_diff=std::max(max_step_diff,d);
    off=next;
   }
   check(max_step_diff<=500'000); // attenuated from 3.6ms to <= 0.5ms
   // Large jump (> P, e.g. pause/recenter) snaps immediately.
   const auto jumped=xrfg::smooth_independent_anchor_offset(off,off+p*2,p,true);
   check(jumped==off+p*2);
  }
 }
 std::puts("WAIT_BOUNDARY_PHASE_LOCK debounce, VDXR straddle escape, and anchor smoothing PASS");
}
static void osr_binding_reserve_tests() {
 const std::int64_t p=11'111'111,due=1'000'000'000;
 xrfg::IndependentDeliveryReserve precise,legacy;
 precise.set_limit(4*p);legacy.set_limit(4*p);
 // The observed arrival was only about 0.16 ms past the tolerated half
 // refresh when the previous policy retained another 11.11 ms.
 constexpr std::int64_t overrun=162'800;
 for(unsigned i=0;i<2;++i) {
  precise.observe(due+p/2+overrun,due,p,2U,true);
  legacy.observe(due+p/2+overrun,due,p);
 }
 check(precise.reserve()==overrun+1'000'000);
 check(legacy.reserve()==p);
 check(!xrfg::independent_expired(due,due+p/2+overrun,precise.reserve(),p));
 check(precise.take_refill()==precise.reserve());
 // An observation from a previous generator cannot combine with an OFA
 // sample to earn an increase. A persistent larger overrun can still grow.
 xrfg::IndependentDeliveryReserve transition;
 transition.set_limit(4*p);
 transition.observe(due+2*p,due,p);
 transition.observe(due+2*p,due,p,2U,true);
 check(!transition.reserve());
 transition.observe(due+2*p,due,p,2U,true);
 check(transition.reserve()==2*p-p/2+1'000'000);
 check(!xrfg::independent_expired(due,due+2*p,transition.reserve(),p));
}

static void osr_binding_source_phase_tests() {
 for(const std::int64_t period:{8'333'333LL,11'111'111LL,13'888'889LL}) {
  xrfg::IndependentSourcePhase phase;
  auto now=1'000'000'000LL;
  std::uint64_t delivered=0, idle=0;
  std::int64_t prior_step{};
  const auto observe=[&](std::int64_t gate,std::int64_t ready_lead) {
   now+=2*period+prior_step;delivered+=2;
   const auto entered=now-period;
   const xrfg::IndependentPairHead head{entered,entered-ready_lead,0,gate};
   prior_step=phase.observe(now,period,2,0,0,delivered,0,idle,false,&head);
   return prior_step;
  };
  const auto guard=std::min<std::int64_t>(1'000'000,period/6);
  const auto backlog=period-100'000;
  // At settled low latency a completed fence can be far ahead of End.
  // A single congested receipt must also leave that source phase alone.
  for(unsigned i=0;i<80;++i)check(!observe(i==65?backlog:guard-10'000,period/2));
  for(unsigned episode=0;episode<2;++episode) {
   auto remaining=backlog;
   for(unsigned source=0;source<100;++source) {
    // The V1080 plateau reports the synthetic copy complete after End,
    // even though almost a whole refresh elapsed behind the previous End.
    if(source==8)check(!observe(guard-10'000,-period*2/7));
    const auto step=observe(remaining,-period*2/7);
    if(source<2)check(!step);
    if(source==8)check(step>0); // one low receipt does not end recovery
    check(step>=0 && step<=200'000 && step<=remaining-guard);
    remaining-=step;
   }
   check(remaining==guard);
   for(unsigned i=0;i<20;++i)check(!observe(guard+period/12,period/2));
  }
  check(phase.trimmed()==2*(backlog-guard));
  ++idle;
  for(unsigned i=0;i<2;++i)check(!observe(backlog,0));
 }
 std::puts("OSR D3D11 source phase recovers repeated binding backlog and holds the low phase");
}

static void osr_binding_slot_phase_tests() {
 for(const std::int64_t period:{8'333'333LL,11'111'111LL,13'888'889LL}) {
  xrfg::IndependentSourcePhase phase;
  auto now=1'000'000'000LL;
  std::uint64_t delivered{},expired{};
  std::int64_t prior_step{};
  const auto observe=[&](std::int64_t copy_lead,bool late_slot) {
   now+=2*period+prior_step;
   delivered+=2;
   const auto entered=now-period;
   const xrfg::IndependentPairHead head{
       entered,entered-period/4,entered-(late_slot?period:0),0,entered-copy_lead};
   prior_step=phase.observe(now,period,2,0,0,delivered,expired,0,false,&head);
   return prior_step;
  };
  const auto guard=std::min<std::int64_t>(3'000'000,period/3);
  const auto backlog=period-300'000;
  for(unsigned pair=0;pair<80;++pair)check(!observe(backlog,false));
  check(!observe(backlog,true));
  check(!observe(backlog,true));
  check(!observe(backlog,false)); // an isolated late burst is not a new phase
  auto lead=backlog;
  for(unsigned pair=0;pair<100;++pair) {
   // The rounded due slot moves on the first few corrections. The copy stays
   // queued comfortably before End until the source phase catches up.
   const auto step=observe(lead,backlog-lead<300'000);
   if(pair<2)check(!step);
   if(pair==2)check(step>0);
   check(step>=0 && step<=200'000 && step<=lead-guard);
   lead-=step;
  }
  check(lead==guard && phase.trimmed()==backlog-guard);
  for(unsigned pair=0;pair<80;++pair)check(!observe(backlog,false));
  ++expired;
  for(unsigned pair=0;pair<2;++pair)check(!observe(backlog,true));
 }
 std::puts("OSR D3D11 source phase recovers the extra slot after binding copy submission");
}

static void physical_replay_cutoff_tests() {
 for(const std::int64_t p:{8'333'333LL,11'111'111LL,13'888'889LL}) {
  constexpr std::int64_t base=2'000'000'000LL;
  const auto anchor_lead=std::min<std::int64_t>(4'500'000,p*2/5);
  xrfg::IndependentDeliveryClock grid;
  grid.claim(base-anchor_lead,p);grid.finish(base-anchor_lead);
  // Consecutive empty-queue heartbeat replays at the physical replay cutoff
  // must stay strictly below the next slot's P/2 + lead floor (preserving full
  // 1P cadence instead of halving to 2P) and ahead of compositor_render_start.
  std::int64_t prev_target=base-anchor_lead;
  for(int i=1;i<=12;++i) {
   const auto vsync=base+i*p;
   const auto begun=vsync-anchor_lead-240'000;
   const auto target=grid.claim(begun,p);
   check(target==prev_target+p); // no skipped physical refresh slot!
   const auto cutoff=begun+p-1'250'000;
   const auto granted=grid.entry_in_window(begun,true,cutoff);
   const auto replay_at=xrfg::independent_physical_replay_cutoff(granted,target,p,grid.lead(),cutoff);
   check(replay_at>=granted && replay_at<cutoff);
   check(replay_at+p/2+grid.lead()<target+p);
   check(replay_at<vsync+p/2); // safely before SteamVR compositor_render_start
   grid.finish(replay_at);
   prev_target=target;
  }
  // Bounds: never earlier than granted, never later than cutoff.
  const auto late_granted=base+p-2'000'000;
  const auto late_cutoff=base+p-1'250'000;
  check(xrfg::independent_physical_replay_cutoff(late_granted,base-anchor_lead,p,300'000,late_cutoff)==late_granted);
 }
 std::puts("PHYSICAL_REPLAY_CUTOFF 72/90/120Hz full-rate heartbeat cadence and compositor margin PASS");
}

static void dynamic_jitter_cushion_tests() {
 for(const std::int64_t p:{8'333'333LL,11'111'111LL,13'888'889LL}) {
  const auto base_target=p/2+2'000'000;
  constexpr std::int64_t base=5'000'000'000LL;
  constexpr unsigned divisor=3;
  // 1. Steady delivery & single isolated glitch (even spanning adjacent frames
  //    <500ms apart, e.g. hitch + refill) keep cushion at 0.
  {
   xrfg::IndependentSourcePhase phase;
   auto now=base;
   std::uint64_t delivered=0,starved=0,idle=0;
   for(unsigned i=0;i<80;++i) {
    now+=divisor*p;delivered+=divisor;
    if(i==45)++idle; // hitch frame
    if(i==46)++starved; // immediate refill frame (<500ms after hitch)
    if(i==47)++starved; // still within 500ms of hitch -> collapsed into 1 glitch
    const auto entered=now-p/4;
    const xrfg::IndependentPairHead head{entered,entered-(base_target+p/8),entered,-1,entered-base_target,entered-(base_target+p/8)};
    const auto step=phase.observe(now,p,divisor,1,base_target,delivered,0,idle,false,&head,true,starved,1);
    check(step==0 && phase.cushion()==0);
   }
  }
  // 2. Startup / low-rate idles (pid32000 regression) & loading pauses do not raise cushion.
  {
   xrfg::IndependentSourcePhase phase;
   auto now=base;
   std::uint64_t delivered=0,idle=0,starved=0;
   for(unsigned i=0;i<40;++i) {
    now+=divisor*p;delivered+=1;++idle;++starved; // startup below full rate
    const auto entered=now-p/4;
    const xrfg::IndependentPairHead head{entered,entered-500'000,entered,-1,entered-500'000,entered-500'000};
    check(phase.observe(now,p,divisor,0,0,delivered,0,idle,false,&head,true,starved,0)==0);
    check(phase.cushion()==0);
   }
   // Loading freeze after warmup resets healthy gate.
   for(unsigned i=0;i<static_cast<unsigned>(1'500'000'000LL/(divisor*p));++i) {
    now+=divisor*p;delivered+=divisor;
    const auto entered=now-p/4;
    const xrfg::IndependentPairHead head{entered,entered-base_target,entered,-1,entered-base_target,entered-base_target};
    phase.observe(now,p,divisor,1,base_target,delivered,0,idle,false,&head,true,starved,1);
   }
   now+=divisor*p*10;++idle;
   xrfg::IndependentPairHead head{now-p/4,now-p/4-base_target,now-p/4,-1,now-p/4-base_target,now-p/4-base_target};
   phase.observe(now,p,divisor,0,0,delivered,0,idle,false,&head,true,starved,0);
   now+=divisor*p;delivered+=divisor;++idle;
   phase.observe(now,p,divisor,0,0,delivered,0,idle,false,&head,true,starved,0);
   check(phase.cushion()==0);
  }
  // 3. Repeated consumer starvation after >=1s steady full-rate warmup raises
  //    cushion by +1P, advances smoothly (hard-capped <= 1P, vetoed when
  //    pending >= divisor, immune to Pimax prepared_at cap), holds while spikes
  //    dip below base_target, and decays cleanly back to 0 after 20s calm.
  {
   xrfg::IndependentSourcePhase phase;
   xrfg::IndependentSourceClock clock;
   auto now=base;
   clock.claim(now,p,divisor);
   std::uint64_t delivered=0,starved=0;
   std::int64_t lead=base_target;
   // Warm up 1.5s at steady full rate so session is past startup.
   for(unsigned i=0;i<static_cast<unsigned>(1'500'000'000LL/(divisor*p));++i) {
    now+=divisor*p;delivered+=divisor;
    const auto entered=now-p/4;
    const xrfg::IndependentPairHead head{entered,entered-lead,entered,-1,entered-lead,entered-lead};
    check(phase.observe(now,p,divisor,1,lead,delivered,0,0,false,&head,true,starved,1)==0);
   }
   // Helper: inject two distinct glitches separated by >= 600ms.
   const auto inject_two_glitches=[&](std::int64_t gap_ns) {
    for(unsigned s=0;s<2;++s) {
     if(s>0) {
      const auto gap_ticks=static_cast<unsigned>((gap_ns+divisor*p-1)/(divisor*p));
      for(unsigned k=0;k<gap_ticks;++k) {
       now+=divisor*p;delivered+=divisor;
       const auto entered=now-p/4;
       const auto copy_age=std::min(lead,p);
       const xrfg::IndependentPairHead head{entered,entered-copy_age,entered,-1,entered-copy_age,entered-lead};
       phase.observe(now,p,divisor,1,lead,delivered,0,0,false,&head,true,starved,1);
      }
     }
     now+=divisor*p;delivered+=divisor;++starved;
     const auto entered=now-p/4;
     const xrfg::IndependentPairHead head{entered,entered-500'000,entered,-1,entered-500'000,entered-500'000};
     check(phase.observe(now,p,divisor,1,500'000,delivered,0,0,false,&head,true,starved,1)==0);
    }
   };
   // Two distinct starved glitches >=500ms apart within 6s engage +1P cushion.
   inject_two_glitches(600'000'000LL);
   check(phase.cushion()==p);
   // Pending >= divisor + cushion_slots must veto advance even when age is below target.
   for(unsigned i=0;i<10;++i) {
    now+=divisor*p;delivered+=divisor;
    const auto entered=now-p/4;
    const xrfg::IndependentPairHead head{entered,entered-lead,entered,-1,entered-lead,entered-lead};
    check(phase.observe(now,p,divisor,1,lead,delivered,0,0,false,&head,true,starved,divisor+1)==0);
   }
   // Proactive advance smoothly builds +1P of lead, even when copy_ready
   // (prepared_at) stays capped at 1P like Pimax shared-sink.
   std::int64_t total_advance=0;
   for(unsigned i=0;i<30;++i) {
    now+=divisor*p;delivered+=divisor;
    const auto entered=now-p/4;
    const auto copy_age=std::min(lead,p); // Pimax prepared_at ceiling
    const xrfg::IndependentPairHead head{entered,entered-copy_age,entered,-1,entered-copy_age,entered-lead};
    const auto step=phase.observe(now,p,divisor,1,lead,delivered,0,0,false,&head,true,starved,1);
    check(step<=0 && -step<=p/2);
    if(step<0) {
     clock.advance(-step,now);
     lead+=-step;
     total_advance+=-step;
    }
   }
   check(total_advance>p/2 && total_advance<=p && lead>=base_target+p-p/4 && lead<=base_target+p);
   check(phase.cushion()==p);
   // While cushion > 0, ordinary +0.35P jitter above target must NOT trigger
   // premature 113500 trimming (deadband is +P/2 while cushioned).
   for(unsigned i=0;i<10;++i) {
    now+=divisor*p;delivered+=divisor;
    const auto entered=now-p/4;
    const auto jitter_age=base_target+p+p*35/100;
    const auto copy_age=std::min(jitter_age,p);
    const xrfg::IndependentPairHead head{entered,entered-copy_age,entered,-1,entered-copy_age,entered-jitter_age};
    check(phase.observe(now,p,divisor,1,jitter_age,delivered,0,0,false,&head,true,starved,1)==0);
   }
   // Periodic spikes dipping into the cushion (age < base_target, zero starvation)
   // keep the cushion engaged over 30s without oscillating or advancing again.
   for(unsigned i=0;i<static_cast<unsigned>(30'000'000'000LL/(divisor*p));++i) {
    now+=divisor*p;delivered+=divisor;
    const auto entered=now-p/4;
    const auto sample_age=(i%100==50)?(base_target-2'000'000):lead;
    const auto copy_age=std::min(sample_age,p);
    const xrfg::IndependentPairHead head{entered,entered-copy_age,entered,-1,entered-copy_age,entered-sample_age};
    const auto step=phase.observe(now,p,divisor,1,sample_age,delivered,0,0,false,&head,true,starved,1);
    check(step==0);
    check(phase.cushion()==p);
   }
   // Recurring disturbances while already at 1P (past 4s cooldown) escalate to 2P,
   // advance smoothly up to 2P, rebuild after a mid-flight freeze drains the
   // buffer (pid18808 t=53s regression), hold while spikes dip below base_target + 1P,
   // and then shrink asymmetrically (2P -> 1P in 3s, 1P -> 0 in 5s).
   inject_two_glitches(600'000'000LL);
   check(phase.cushion()==2*p);
   for(unsigned i=0;i<30;++i) {
    now+=divisor*p;delivered+=divisor;
    const auto entered=now-p/4;
    const auto copy_age=std::min(lead,p);
    const xrfg::IndependentPairHead head{entered,entered-copy_age,entered,-1,entered-copy_age,entered-lead};
    const auto step=phase.observe(now,p,divisor,1,lead,delivered,0,0,false,&head,true,starved,divisor);
    check(step<=0 && -step<=p/2);
    if(step<0) {
     clock.advance(-step,now);
     lead+=-step;
     total_advance+=-step;
    }
   }
   check(lead>=base_target+2*p-p/4 && lead<=base_target+2*p);
   // Post-freeze rebuild: simulate a freeze (starved/idle) draining lead from 2P
   // back down to base_target + p/4; cushion must rebuild lead back to 2P instead
   // of staying permanently locked out (pid18808 regression).
   {
    now+=divisor*p;delivered+=divisor;++starved;
    lead=base_target+p/4;
    const auto entered=now-p/4;
    const xrfg::IndependentPairHead head{entered,entered-500'000,entered,-1,entered-500'000,entered-500'000};
    check(phase.observe(now,p,divisor,1,500'000,delivered,0,0,false,&head,true,starved,1)==0);
    std::int64_t rebuilt=0;
    for(unsigned i=0;i<40;++i) {
     now+=divisor*p;delivered+=divisor;
     const auto ent=now-p/4;
     const auto copy_age=std::min(lead,p);
     const xrfg::IndependentPairHead h{ent,ent-copy_age,ent,-1,ent-copy_age,ent-lead};
     const auto step=phase.observe(now,p,divisor,1,lead,delivered,0,0,false,&h,true,starved,divisor);
     check(step<=0 && -step<=p/2);
     if(step<0){clock.advance(-step,now);lead+=-step;rebuilt+=-step;}
    }
    check(rebuilt>=p && lead>=base_target+2*p-p/4 && lead<=base_target+2*p);
   }
   // Consecutive starved-streak rebuild (pid7416 t=63.6s quirk): if a freeze
   // pins headAge near 0.1ms so every frame starves without replaying, cushion
   // must still advance out of the rut after 3 starved ticks.
   {
    lead=110'000;
    std::int64_t streak_advance=0;
    for(unsigned i=0;i<6;++i) {
     now+=divisor*p;delivered+=divisor;++starved;
     const auto ent=now-p/4;
     const xrfg::IndependentPairHead h{ent,ent-lead,ent,-1,ent-lead,ent-lead};
     const auto step=phase.observe(now,p,divisor,1,lead,delivered,0,0,false,&h,true,starved,1);
     if(step<0){clock.advance(-step,now);lead+=-step;streak_advance+=-step;}
    }
    check(streak_advance>=p/2 && lead>p/2);
    // Finish rebuilding to 2P normally now that frames no longer starve.
    for(unsigned i=0;i<40;++i) {
     now+=divisor*p;delivered+=divisor;
     const auto ent=now-p/4;
     const auto copy_age=std::min(lead,p);
     const xrfg::IndependentPairHead h{ent,ent-copy_age,ent,-1,ent-copy_age,ent-lead};
     const auto step=phase.observe(now,p,divisor,1,lead,delivered,0,0,false,&h,true,starved,divisor);
     if(step<0){clock.advance(-step,now);lead+=-step;}
    }
    check(lead>=base_target+2*p-p/4 && lead<=base_target+2*p);
   }
   // Spikes dipping into the 2P tier (< base_target + p) every ~2.5s hold 2P over 15s.
   const auto spike_interval_2p=static_cast<unsigned>(2'500'000'000LL/(divisor*p));
   for(unsigned i=0;i<static_cast<unsigned>(15'000'000'000LL/(divisor*p));++i) {
    now+=divisor*p;delivered+=divisor;
    const auto entered=now-p/4;
    const auto sample_age=(i%spike_interval_2p==spike_interval_2p/2)?(base_target+p-2'000'000):lead;
    const auto copy_age=std::min(sample_age,p);
    const xrfg::IndependentPairHead head{entered,entered-copy_age,entered,-1,entered-copy_age,entered-sample_age};
    check(phase.observe(now,p,divisor,1,sample_age,delivered,0,0,false,&head,true,starved,2)==0);
    check(phase.cushion()==2*p);
   }
   // Anchor clean_since_ with one final 2P dip, then verify asymmetric decay:
   // 2P -> 1P after 3s, 1P -> 0 after another 5s, trimming lead back to base_target.
   {
    now+=divisor*p;delivered+=divisor;
    const auto entered=now-p/4;
    const auto dip_age=base_target+p-2'000'000;
    const auto copy_age=std::min(dip_age,p);
    const xrfg::IndependentPairHead head{entered,entered-copy_age,entered,-1,entered-copy_age,entered-dip_age};
    check(phase.observe(now,p,divisor,1,dip_age,delivered,0,0,false,&head,true,starved,2)==0);
    check(phase.cushion()==2*p);
   }
   const auto clean_start=now;
   std::int64_t t_1p=0,t_0=0;
   for(unsigned i=0;i<static_cast<unsigned>(14'000'000'000LL/(divisor*p));++i) {
    now+=divisor*p;delivered+=divisor;
    const auto entered=now-p/4;
    const auto copy_age=std::min(lead,p);
    const xrfg::IndependentPairHead head{entered,entered-copy_age,entered,-1,entered-copy_age,entered-lead};
    const auto step=phase.observe(now,p,divisor,1,lead,delivered,0,0,false,&head,true,starved,1);
    if(!t_1p && phase.cushion()==p)t_1p=now-clean_start;
    if(!t_0 && phase.cushion()==0)t_0=now-clean_start;
    if(step>0)lead-=step;
   }
   check(t_1p>=3'000'000'000LL && t_1p<=3'500'000'000LL);
   check(t_0-t_1p>=5'000'000'000LL && t_0-t_1p<=5'500'000'000LL);
   check(phase.cushion()==0 && lead<=base_target+p/4);
  }
  // 3b. Mild grace-rescued starvation (starved increments, severe_starved does
  //     not) must NOT arm cushion from 0 -> 1P or escalate 1P -> 2P, while
  //     still unlocking post-freeze rebuild when cushion > 0.
  {
   xrfg::IndependentSourcePhase phase;
   auto now=base;
   std::uint64_t delivered=0,starved=0,severe=0;
   for(unsigned i=0;i<static_cast<unsigned>(1'500'000'000LL/(divisor*p));++i) {
    now+=divisor*p;delivered+=divisor;
    const auto entered=now-p/4;
    const xrfg::IndependentPairHead head{entered,entered-base_target,entered,-1,entered-base_target,entered-base_target};
    phase.observe(now,p,divisor,1,base_target,delivered,0,0,false,&head,true,starved,1,severe);
   }
   // Multiple mild grace saves >500ms apart stay at cushion=0.
   for(unsigned g=0;g<4;++g) {
    for(unsigned k=0;k<static_cast<unsigned>(700'000'000LL/(divisor*p));++k) {
     now+=divisor*p;delivered+=divisor;
     const auto entered=now-p/4;
     const xrfg::IndependentPairHead head{entered,entered-base_target,entered,-1,entered-base_target,entered-base_target};
     check(phase.observe(now,p,divisor,1,base_target,delivered,0,0,false,&head,true,starved,1,severe)==0);
    }
    now+=divisor*p;delivered+=divisor;++starved;
    const auto entered=now-p/4;
    const xrfg::IndependentPairHead head{entered,entered-500'000,entered,-1,entered-500'000,entered-500'000};
    check(phase.observe(now,p,divisor,1,500'000,delivered,0,0,false,&head,true,starved,1,severe)==0);
    check(phase.cushion()==0);
   }
   // Two severe disturbances >=500ms apart arm 1P.
   for(unsigned s=0;s<2;++s) {
    if(s>0) {
     for(unsigned k=0;k<static_cast<unsigned>(600'000'000LL/(divisor*p)+1);++k) {
      now+=divisor*p;delivered+=divisor;
      const auto entered=now-p/4;
      const xrfg::IndependentPairHead head{entered,entered-base_target,entered,-1,entered-base_target,entered-base_target};
      phase.observe(now,p,divisor,1,base_target,delivered,0,0,false,&head,true,starved,1,severe);
     }
    }
    now+=divisor*p;delivered+=divisor;++starved;++severe;
    const auto entered=now-p/4;
    const xrfg::IndependentPairHead head{entered,entered-500'000,entered,-1,entered-500'000,entered-500'000};
    phase.observe(now,p,divisor,1,500'000,delivered,0,0,false,&head,true,starved,1,severe);
   }
   check(phase.cushion()==p);
   std::int64_t lead=base_target;
   for(unsigned i=0;i<30;++i) {
    now+=divisor*p;delivered+=divisor;
    const auto entered=now-p/4;
    const auto copy_age=std::min(lead,p);
    const xrfg::IndependentPairHead head{entered,entered-copy_age,entered,-1,entered-copy_age,entered-lead};
    const auto step=phase.observe(now,p,divisor,1,lead,delivered,0,0,false,&head,true,starved,1,severe);
    if(step<0)lead+=-step;
   }
   check(lead>=base_target+p-p/4);
   // A mild starved drain while cushion==1P still unlocks post-freeze rebuild
   // without escalating cushion to 2P.
   now+=divisor*p;delivered+=divisor;++starved;
   lead=500'000;
   {
    const auto entered=now-p/4;
    const xrfg::IndependentPairHead head{entered,entered-lead,entered,-1,entered-lead,entered-lead};
    check(phase.observe(now,p,divisor,1,lead,delivered,0,0,false,&head,true,starved,1,severe)==0);
   }
   std::int64_t mild_rebuilt=0;
   for(unsigned i=0;i<30;++i) {
    now+=divisor*p;delivered+=divisor;
    const auto entered=now-p/4;
    const auto copy_age=std::min(lead,p);
    const xrfg::IndependentPairHead head{entered,entered-copy_age,entered,-1,entered-copy_age,entered-lead};
    const auto step=phase.observe(now,p,divisor,1,lead,delivered,0,0,false,&head,true,starved,1,severe);
    if(step<0){lead+=-step;mild_rebuilt+=-step;}
   }
   check(mild_rebuilt>=p/2 && phase.cushion()==p);
  }
  // 3c. v1364: Empty queue (pending == 0) MUST veto trimming even when a stale
  //     previous-batch head had high age, and trimming resumes once pending >= 1.
  {
   xrfg::IndependentSourcePhase empty_q;
   auto t3=base;
   std::uint64_t d3=0;
   const auto high_age=base_target+p;
   for(unsigned i=0;i<10;++i) {
    t3+=divisor*p;d3+=divisor;
    const auto entered=t3-p/4;
    const xrfg::IndependentPairHead head{entered,entered-high_age,entered,-1,entered-high_age,entered-high_age};
    check(empty_q.observe(t3,p,divisor,0,high_age,d3,0,0,false,&head,true,0,0)==0);
   }
   bool trimmed_when_nonempty=false;
   for(unsigned i=0;i<10;++i) {
    t3+=divisor*p;d3+=divisor;
    const auto entered=t3-p/4;
    const xrfg::IndependentPairHead head{entered,entered-high_age,entered,-1,entered-high_age,entered-high_age};
    if(empty_q.observe(t3,p,divisor,1,high_age,d3,0,0,false,&head,true,0,1)>0)trimmed_when_nonempty=true;
   }
   check(trimmed_when_nonempty);
  }
  // 4. Hard cap: cushion never exceeds 2P, respects 4s escalation cooldown, and
  //    cumulative advance never loops even if observed age refuses to rise.
  {
   xrfg::IndependentSourcePhase phase;
   auto now=base;
   std::uint64_t delivered=0,starved=0;
   for(unsigned i=0;i<static_cast<unsigned>(1'500'000'000LL/(divisor*p));++i) {
    now+=divisor*p;delivered+=divisor;
    const auto entered=now-p/4;
    const xrfg::IndependentPairHead head{entered,entered-base_target,entered,-1,entered-base_target,entered-base_target};
    phase.observe(now,p,divisor,1,base_target,delivered,0,0,false,&head,true,starved,1);
   }
   const auto inject_pair=[&]() {
    for(unsigned s=0;s<2;++s) {
     if(s>0) {
      for(unsigned k=0;k<static_cast<unsigned>(600'000'000LL/(divisor*p)+1);++k) {
       now+=divisor*p;delivered+=divisor;
       const auto entered=now-p/4;
       const xrfg::IndependentPairHead head{entered,entered-base_target,entered,-1,entered-base_target,entered-base_target};
       phase.observe(now,p,divisor,1,base_target,delivered,0,0,false,&head,true,starved,1);
      }
     }
     now+=divisor*p;delivered+=divisor;++starved;
     const auto entered=now-p/4;
     const xrfg::IndependentPairHead head{entered,entered-500'000,entered,-1,entered-500'000,entered-500'000};
     phase.observe(now,p,divisor,1,500'000,delivered,0,0,false,&head,true,starved,1);
    }
   };
   // Immediate pair arms 1P; another pair 2s later (inside 4s cooldown) must NOT jump to 2P.
   inject_pair();
   check(phase.cushion()==p);
   for(unsigned i=0;i<static_cast<unsigned>(2'000'000'000LL/(divisor*p));++i) {
    now+=divisor*p;delivered+=divisor;
    const auto entered=now-p/4;
    const xrfg::IndependentPairHead head{entered,entered-base_target,entered,-1,entered-base_target,entered-base_target};
    phase.observe(now,p,divisor,1,base_target,delivered,0,0,false,&head,true,starved,1);
   }
   inject_pair();
   check(phase.cushion()==p);
   // Past 4s cooldown, repeated pairs escalate to 2P and hard-cap at 2P.
   for(unsigned burst=0;burst<3;++burst) {
    for(unsigned i=0;i<static_cast<unsigned>(4'500'000'000LL/(divisor*p));++i) {
     now+=divisor*p;delivered+=divisor;
     const auto entered=now-p/4;
     const xrfg::IndependentPairHead head{entered,entered-base_target,entered,-1,entered-base_target,entered-base_target};
     phase.observe(now,p,divisor,1,base_target,delivered,0,0,false,&head,true,starved,1);
    }
    inject_pair();
   }
   check(phase.cushion()==2*p);
   std::int64_t stuck_advance=0;
   for(unsigned i=0;i<180;++i) {
    now+=divisor*p;delivered+=divisor;
    const auto entered=now-p/4;
    const xrfg::IndependentPairHead head{entered,entered-base_target,entered,-1,entered-base_target,entered-base_target};
    const auto step=phase.observe(now,p,divisor,1,base_target,delivered,0,0,false,&head,true,starved,1);
    if(step<0)stuck_advance+=-step;
   }
   check(stuck_advance<=p);
   // Even after another starved tick, stuck-age latch prevents looping while age stays flat.
   now+=divisor*p;delivered+=divisor;++starved;
   {
    const auto entered=now-p/4;
    const xrfg::IndependentPairHead head{entered,entered-500'000,entered,-1,entered-500'000,entered-500'000};
    phase.observe(now,p,divisor,1,500'000,delivered,0,0,false,&head,true,starved,1);
   }
   for(unsigned i=0;i<60;++i) {
    now+=divisor*p;delivered+=divisor;
    const auto entered=now-p/4;
    const xrfg::IndependentPairHead head{entered,entered-base_target,entered,-1,entered-base_target,entered-base_target};
    check(phase.observe(now,p,divisor,1,base_target,delivered,0,0,false,&head,true,starved,1)==0);
   }
  }
  // 5. IndependentSourceClock::advance pulls next_ earlier and never moves it
  //    later when floor > next_ (slow-game safety).
  {
   xrfg::IndependentSourceClock clock;
   const auto t0=clock.claim(base,p,divisor);
   check(t0==base);
   clock.advance(p/2,base);
   const auto t1=clock.claim(base+p,p,divisor);
   check(t1==base+divisor*p-p/2);
   clock.advance(p/2,t1+divisor*p*2);
   const auto t2=clock.claim(t1+p,p,divisor);
   check(t2==t1+divisor*p);
  }
 }
 std::puts("DYNAMIC_JITTER_CUSHION 72/90/120Hz: 500ms glitch debounce, startup/pause veto, 1P->2P escalation & 4s cooldown, post-freeze rebuild, stuck-age latch, +P/2 cushioned trim band, 2P->1P->0 decay PASS");
}

static void v1353_smooth_trim_and_copy_floor_tests() {
 for(const std::int64_t p:{8'333'333LL,11'111'111LL,13'888'889LL}) {
  const auto base_target=p/2+2'000'000;
  const auto copy_floor=std::min(base_target,p*3/4);
  const auto max_trim=std::min<std::int64_t>(2'000'000,p/6);
  constexpr std::int64_t base=8'000'000'000LL;
  constexpr unsigned divisor=3;
  // 1. Excess lead after cushion decay must bleed smoothly (<= min(2ms, P/6)
  //    per trim step) instead of injecting a single +1P (~13.9ms) hitch.
  {
   xrfg::IndependentSourcePhase phase;
   auto now=base;
   std::uint64_t delivered=0;
   std::int64_t lead=base_target+p;
   unsigned trim_steps=0;
   for(unsigned i=0;i<120;++i) {
    now+=divisor*p;delivered+=divisor;
    const auto entered=now-p/4;
    const auto copy_age=std::min(lead,p);
    const xrfg::IndependentPairHead head{entered,entered-copy_age,entered,-1,entered-copy_age,entered-lead};
    const auto step=phase.observe(now,p,divisor,1,lead,delivered,0,0,false,&head,true,0,1);
    check(step>=0 && step<=max_trim);
    if(step>0){++trim_steps;lead-=step;}
   }
   check(trim_steps>=4 && lead<=base_target+p/4);
  }
  // 2. VDXR/Pimax blocking-EndFrame regression (AnderK pid14508): when
  //    source_ready age exceeds base_target + P/4 (e.g. 13.5ms at 72Hz) but
  //    actual copy_age (entered - prepared_at) is already <= copy_floor
  //    (e.g. 4.5ms), trimming MUST be vetoed so the consumer is not starved.
  {
   xrfg::IndependentSourcePhase phase;
   auto now=base;
   std::uint64_t delivered=0;
   for(unsigned i=0;i<40;++i) {
    now+=divisor*p;delivered+=divisor;
    const auto entered=now-p/4;
    const auto synth_age=base_target+p/2;
    const auto low_copy_age=copy_floor-1'500'000;
    const xrfg::IndependentPairHead head{entered,entered-low_copy_age,entered,-1,entered-low_copy_age,entered-synth_age};
    check(phase.observe(now,p,divisor,1,low_copy_age,delivered,0,0,false,&head,true,0,1)==0);
   }
  }
  // 3. When copy_age sits slightly above copy_floor (e.g. +800us) while
  //    source_ready age is much larger, step must be capped to copy_slack
  //    so trimming never pushes copy_age below copy_floor.
  {
   xrfg::IndependentSourcePhase phase;
   auto now=base;
   std::uint64_t delivered=0;
   constexpr std::int64_t slack=800'000;
   std::int64_t trimmed=0;
   for(unsigned i=0;i<20;++i) {
    now+=divisor*p;delivered+=divisor;
    const auto entered=now-p/4;
    const auto synth_age=base_target+p-trimmed;
    const auto copy_age=copy_floor+slack-trimmed;
    const xrfg::IndependentPairHead head{entered,entered-copy_age,entered,-1,entered-copy_age,entered-synth_age};
    const auto step=phase.observe(now,p,divisor,1,copy_age,delivered,0,0,false,&head,true,0,1);
    check(step>=0 && step<=slack);
    trimmed+=step;
   }
   check(trimmed==slack);
  }
 }
 std::puts("V1353_SMOOTH_TRIM_AND_COPY_FLOOR 72/90/120Hz: bounded <=2ms bleed, VDXR/Pimax low copy_age veto, and copy_slack cap PASS");
}

static void runtime_half_rate_detector_tests() {
 for(const std::int64_t p:{8'333'333LL,11'111'111LL,13'888'889LL}) {
  // 1. Period-doubling runtimes (StrandXR Auto-Gear, SteamVR Motion Smoothing,
  //    VDXR SSW, Pimax Smart Smoothing): requires >= 2 consecutive doubled periods,
  //    protects effective_period == P_base, and recovers cleanly.
  {
   xrfg::RuntimeHalfRateDetector d;
   std::int64_t t=10'000'000'000LL;
   for(int i=0;i<5;++i) {
    t+=p;
    const auto o=d.observe(p,t);
    check(!o.active && !o.transitioned && o.effective_period==p);
   }
   // Single-frame alternating spike must NOT false-trigger.
   t+=p;
   const auto spike=d.observe(p*2,t);
   check(!spike.active && !spike.transitioned);
   t+=p;
   const auto after_spike=d.observe(p,t);
   check(!after_spike.active && !after_spike.transitioned);
   // Sustained 2*P triggers on 2nd consecutive cycle and protects effective_period.
   t+=p*2;
   const auto h1=d.observe(p*2,t);
   check(!h1.active);
   t+=p*2;
   const auto h2=d.observe(p*2,t);
   check(h2.active && h2.transitioned && h2.effective_period==p);
   // Recovery after 2 consecutive full-rate cycles.
   t+=p;
   const auto r1=d.observe(p,t);
   check(r1.active && !r1.transitioned && r1.effective_period==p);
   t+=p;
   const auto r2=d.observe(p,t);
   check(!r2.active && r2.transitioned && r2.effective_period==p);
  }
  // 2. Meta Horizon Link Auto-ASW: predictedDisplayPeriod stays P while
  //    predictedDisplayTime advances by 2*P for >= 3 consecutive cycles.
  {
   xrfg::RuntimeHalfRateDetector d;
   std::int64_t t=20'000'000'000LL;
   for(int i=0;i<4;++i){t+=p;check(!d.observe(p,t).active);}
   // Large pause/hitch (>= 4*P) must NOT trigger Auto-ASW.
   t+=p*10;
   check(!d.observe(p,t).active);
   t+=p*2;check(!d.observe(p,t).active);
   t+=p*2;check(!d.observe(p,t).active);
   t+=p*2;
   const auto asw=d.observe(p,t);
   check(asw.active && asw.transitioned && asw.effective_period==p);
   // Full-rate recovery clears after 3 consecutive 1*P steps.
   t+=p;check(d.observe(p,t).active);
   t+=p;check(d.observe(p,t).active);
   t+=p;
   const auto recovered=d.observe(p,t);
   check(!recovered.active && recovered.transitioned && recovered.effective_period==p);
  }
 }
 // 3. Refresh-rate step down (120 Hz -> 90 Hz = 1.33x < 1.75x) is NOT half-rate.
 {
  xrfg::RuntimeHalfRateDetector d;
  std::int64_t t=30'000'000'000LL;
  for(int i=0;i<4;++i){t+=8'333'333LL;check(!d.observe(8'333'333LL,t).active);}
  for(int i=0;i<6;++i){t+=11'111'111LL;check(!d.observe(11'111'111LL,t).active);}
 }
 std::puts("RUNTIME_HALF_RATE_DETECTOR 72/90/120Hz: period-doubling, Meta ASW delta-doubling, hitch/refresh-change immunity PASS");
}

int main(){
 physical_clock_lock_tests();
 wait_boundary_phase_lock_tests();
 physical_replay_cutoff_tests();
 runtime_half_rate_detector_tests();
 dynamic_jitter_cushion_tests();
 v1353_smooth_trim_and_copy_floor_tests();
 spacing_replay_tests();
 osr_binding_reserve_tests();
 osr_binding_source_phase_tests();
 osr_binding_slot_phase_tests();
 source_phase_tests();
 aer_copy_overlap_tests();
 stereo_recovery_tests();
 batch_deadline_tests();
 osr_pair_phase_tests();
 // Captured-shaped startup backlog: older work completes in19ms and the
 // current job in44ms, followed by25ms/source. Keep exactly the same GPU
 // service and output schedule. A source budget can still remove19ms of
 // steady source age by admitting the next render later, not its output.
 const auto pipeline=[](bool bounded) {
  std::array<std::array<long long,2>,512> samples{};
  std::deque<long long> gpu{19,44};long long previous_end=0,tail=44;
  for(auto& sample:samples) {
   const auto requested=previous_end;auto start=requested;
   while(!gpu.empty() && gpu.front()<=start)gpu.pop_front();
   while(bounded && !xrfg::independent_source_budget_available(gpu.size(),false,0,false)) {
    start=gpu.front();gpu.pop_front();
   }
   const auto rendered=start+25;tail=std::max(tail,rendered)+25;
   gpu.push_back(tail);sample={tail,tail-requested};previous_end=rendered;
  }
  return samples;
 };
 const auto old_pipeline=pipeline(false),bounded_pipeline=pipeline(true);
 for(std::size_t i=0;i<old_pipeline.size();++i) {
  check(old_pipeline[i][0]==bounded_pipeline[i][0]); // same frames, same delivery times
  if(i){check(old_pipeline[i][1]==69);check(bounded_pipeline[i][1]==50);}
 }
 std::puts("SOURCE_BUDGET_MODEL unchanged25ms output cadence,512 outputs; steady input age69->50ms PASS (model,not game evidence)");
 for(auto p:{8'333'333LL,11'111'111LL,13'888'889LL})for(unsigned factor:{1U,2U,3U,4U}){
  xrfg::IndependentSourceClock clock;long long now=1'000'000'000,previous=0;
  for(int i=0;i<1000;++i){auto at=clock.claim(now,p,factor);if(previous)check(at-previous==p*factor);previous=at;now=at+100;}
  auto late=clock.claim(previous+p*factor*5+123,p,factor);
  check(late==previous+p*factor*5+123);
  check(clock.claim(late+1,p,factor)==late+p*factor);
  // Repeated unwaited claims (e.g. if a caller skipped sleeping) must never
  // let next_ drift seconds ahead of wall-clock now.
  for(int i=0;i<500;++i){const auto at=clock.claim(late,p,factor);check(at>=late && at<=late+p*factor*2);}
  clock.reset();check(clock.claim(late,p,1)==late);
 }
 {
  // 11ns period rounding jitter (11,111,100 <-> 11,111,111) must not reset phase,
  // and stepping 4X -> 3X must re-anchor smoothly instead of emitting a zero-wait burst.
  xrfg::IndependentSourceClock clock;
  const long long t0=clock.claim(1'000'000'000LL,11'111'111LL,3);
  const long long t1=clock.claim(t0+14'000'000LL,11'111'100LL,3);
  check(t1==t0+33'333'333LL);
  const long long t2=clock.claim(t1+14'000'000LL,11'111'111LL,3);
  check(t2==t1+33'333'300LL);
  xrfg::IndependentSourceClock trans;
  const long long a0=trans.claim(1'000'000'000LL,11'111'111LL,4);
  const long long a1=trans.claim(a0+14'000'000LL,11'111'111LL,3);
  check(a1==a0+33'333'333LL);
 }
 const long long p=11'111'111,base=1'000'000'000;
 check(xrfg::independent_first_deadline(base,p,base)==base+p);
 check(xrfg::independent_first_deadline(base+1,p,base)==base+2*p);
 check(xrfg::independent_first_deadline(base+3*p+1,p,base+8*p)==base+5*p);
 check(!xrfg::independent_expired(base+p,base+p,0,p));
 check(!xrfg::independent_expired(base+p,base+p+180'000,0,p));
 check(xrfg::independent_expired(base+p,base+2*p,0,p));
 check(!xrfg::independent_expired(base+p,base+2*p,p,p));
 check(xrfg::independent_expired(base+p,base+3*p,p,p));
 check(xrfg::independent_window_end(base,base+3*p,p)==base+p);
 check(xrfg::independent_window_end(base,base+p/2,p)==base+p/2);
 check(xrfg::independent_window_end(base,0,p)==base+p);
 check(xrfg::independent_window_end(base,base-p,p)==base-p);
 xrfg::IndependentDeliveryReserve high;high.set_limit(3*p);
 high.observe(base+3*p+p*3/5,base+p,p);high.observe(base+3*p+p*3/5,base+p,p);
 check(high.reserve()==3*p);
 // Captured DetNoir pattern: late S (~2.8P) alternates with B (~1.8P).
 // Low must earn its ONE period, even though it cannot cover every miss.
 // The selected limit is a ceiling, never a loading/stall classifier.
 for(auto physical:{8'333'333LL,11'111'111LL,13'888'889LL})for(unsigned cap=0;cap<=3;++cap) {
  xrfg::IndependentDeliveryReserve captured;captured.set_limit(cap*physical);
  for(unsigned pair=0;pair<32;++pair) {
   for(auto late:{physical*28/10,physical*18/10}) {
    captured.observe(base+late,base+captured.reserve(),physical);
    check(captured.reserve()<=cap*physical);
   }
   check(captured.reserve()==cap*physical);
  }
  check(captured.take_refill()==cap*physical && !captured.take_refill());
  captured.observe(base+captured.reserve()+9*physical,base+captured.reserve(),physical);
  check(captured.reserve()==cap*physical && !captured.take_refill()); // pause holds learned margin
  captured.set_limit(0);
  for(int i=0;i<64;++i)captured.observe(base+physical*3,base,physical);
  check(captured.reserve()==0 && !captured.take_refill());
 }
 for(unsigned queued=0;queued<4;++queued)for(bool submit:{false,true})
  for(unsigned ready_queue=0;ready_queue<4;++ready_queue)for(bool completing:{false,true}) {
   check(xrfg::independent_source_budget_available(queued,submit,ready_queue,completing)==
       (queued+unsigned(submit)+ready_queue+unsigned(completing)<2));
   check(xrfg::independent_source_budget_available(queued,submit,ready_queue,completing,1)==
       (queued+unsigned(submit)+ready_queue+unsigned(completing)<3));
  }
 xrfg::IndependentSourceClock clock;check(clock.claim(base,p,2)==base);
 clock.defer_to(base+6*p);check(clock.claim(base+6*p+1,p,2)==base+8*p);
 check(xrfg::independent_recovery_delay(2,2,p,0)==0);
 check(xrfg::independent_recovery_delay(4,2,p,0)==2*p);
 check(xrfg::independent_recovery_delay(8,2,p,0)==6*p);
 check(xrfg::independent_recovery_delay(3,1,p,p/2)==2*p-p/2);
 // Owner packet12846 was prepared and discarded BEFORE its due timestamp.
 check(!xrfg::independent_expired(166666720271833LL,166666715211900LL,0,p));
 for(auto physical:{8'333'333LL,11'111'111LL,13'888'889LL}) {
  xrfg::IndependentDeliveryClock grid;
  check(grid.claim(base,physical)==base);
  grid.finish(base); // first native handoff seeds the phase only once
  long long last=base;
  for(int i=1;i<=3000;++i) {
   const auto target=grid.claim(last+1,physical);
   check(target==base+i*physical);
   const auto entry=grid.entry(last+1);
   check(entry==target-grid.lead() && grid.lead()==300'000);
   const auto overhead=150'000+(i%7)*30'000; // measured-scale Wait/Begin/Release cost
   last=entry+overhead;
   grid.finish(last);
  }
  check(grid.target()==base+3001*physical); // no accumulated +0.2ms/frame
  const auto delayed=last+7*physical;
  auto recovered=grid.claim(delayed,physical);
  check(recovered>=delayed-physical/2 && recovered<=delayed+physical/2);
  grid.finish(delayed);
  check(grid.claim(delayed+1,physical)>=delayed+physical/2); // no short catch-up burst
 }
 xrfg::IndependentDeliveryReserve reserve;reserve.set_limit(p);
 for(int i=0;i<256;++i)reserve.observe(base,base+p,p);
 check(!reserve.reserve() && !reserve.take_refill());
 for(int i=0;i<64;++i)reserve.observe(base+p+180'000,base+p,p);
 check(!reserve.reserve()); // same-slot scheduling jitter is not a miss
 reserve.observe(base+2*p+180'000,base+p,p);check(!reserve.reserve());
 reserve.observe(base+2*p+180'000,base+p,p);check(reserve.reserve()==p);
 check(reserve.take_refill()==p && !reserve.take_refill());
 const auto before=reserve.reserve();for(int i=0;i<128;++i)reserve.observe(base,base+p,p);
 check(reserve.reserve()==before); // observations alone cannot lower allowance
 for(int i=0;i<256;++i)reserve.observe(base+2*p,base+p,p);
 check(reserve.reserve()<=p);
 const auto held=reserve.reserve();reserve.observe(base+10*p,base+p,p);check(reserve.reserve()==held);
 for(int frames=0;frames<=3;++frames) {
  xrfg::IndependentDeliveryReserve capped;capped.set_limit(frames*p);
  for(int i=0;i<100;++i){capped.observe(base+2*p,base+p,p);check(capped.reserve()<=frames*p);}
  check(capped.reserve()==frames*p);
  check(capped.take_refill()<=frames*p && !capped.take_refill());
  capped.set_limit(p);check(capped.reserve()<=p);
  capped.set_limit(0);check(!capped.reserve() && !capped.take_refill());
  for(int i=0;i<64;++i)capped.observe(base+2*p,base+p,p);
  check(!capped.reserve() && !capped.take_refill());
  capped.set_limit(3*p);capped.observe(base+2*p,base+p,p);capped.observe(base+2*p,base+p,p);
  capped.set_limit(0);check(!capped.take_refill());
 }
 automatic_buffer_tests();
 for(unsigned factor=1;factor<=4;++factor)for(unsigned extra=0;extra<=4;++extra)
  for(unsigned ready=0;ready<=16;++ready)for(unsigned native=0;native<=8;++native)
   check(xrfg::independent_delivery_budget_available(0,ready,native,factor,extra*p,p)==
       (ready+native+factor<=2*factor+extra));
 check(!xrfg::independent_delivery_budget_available(0,0,2,1,0,p));
 check(xrfg::independent_delivery_budget_available(0,0,1,1,0,p));
 check(xrfg::independent_delivery_budget_available(0,0,2,1,p,p));
 check(!xrfg::independent_delivery_budget_available(1,2,1,2,0,p));
 std::puts("DELIVERY_BUDGET 1X..4X: GPU batches plus ready/native ownership; two-batch baseline and bounded earned credits PASS");
 std::puts("Independent source clock:72/90/120Hz,1X..4X,late return/no rounding skip/no burst/reset PASS");
}
struct RecoverySample {long long at{},age{};};
std::vector<RecoverySample> transient_queue_model(long long p,bool recover,unsigned factor=2,bool split_aer=false,bool optical_stereo=false) {
 struct Frame {long long ready{},origin{};unsigned id{};long long offset{};};
 constexpr long long base=1'000'000'000;
 std::deque<Frame> queue;
 for(unsigned n=0;n<4;++n)queue.push_back({base-p/2,base-p,n});
 unsigned produced=4,delivered=0,idle=0,pauses=0;
 long long residence=0,native=base,previous_source=0;
 xrfg::IndependentSourceClock clock;xrfg::IndependentSourcePhase phase;
 auto source=clock.claim(base,p,factor);
 std::vector<RecoverySample> out;
 unsigned slot=0;
 const auto consume=[&] {
  // Two finite missed native appointments leave queued age, not a permanent
  // extra generator cost. Afterwards the runtime has its original capacity.
  if(slot==static_cast<unsigned>(2'000'000'000/p) || slot==static_cast<unsigned>(4'000'000'000/p)) {
   ++idle;++pauses;
  } else if(!queue.empty() && queue.front().ready<=native) {
   auto frame=queue.front();queue.pop_front();check(frame.id==delivered++);
   const auto age=xrfg::independent_queue_residence(native,frame.ready,p,frame.offset);
   residence=residence?residence+(age-residence)/16:age;
   out.push_back({native-base,native-frame.origin});
  } else ++idle;
  ++slot;native+=p;
 };
 while(native<base+12'000'000'000LL) {
  if(source<=native) {
   unsigned ready=0;for(const auto& frame:queue)if(frame.ready<=source)++ready;
   const auto step=recover?phase.observe(source,p,factor,ready,residence,delivered,0,idle,split_aer,nullptr,optical_stereo):0;
   check(step>=0 && step<=(optical_stereo?500'000:200'000) &&
       step<=factor*p*(optical_stereo?24:8)/1000+(optical_stereo?14'000:2'000));
   clock.postpone(step);const auto actual=source+step;
   if(previous_source)check(actual-previous_source>=factor*p); // never a producer catch-up
   previous_source=actual;
   while(native<actual)consume();
   for(unsigned n=0;n<factor;++n)queue.push_back({actual+p/2,actual,produced++,optical_stereo?n*p:0});
   source=clock.claim(actual+100,p,factor);
  }else consume();
 }
 check(pauses==2 && idle==2); // all other native appointments deliver fresh work
 while(!queue.empty())consume();
 check(delivered==produced); // no lost/invented/reordered frame IDs
 return out;
}
void source_phase_tests() {
 for(const auto p:{8'333'333LL,11'111'111LL,13'888'889LL}) {
  const auto old=transient_queue_model(p,false),recovered=transient_queue_model(p,true);
  const auto age=[](const auto& values,long long first,long long last) {
   std::vector<long long> window;for(auto sample:values)if(sample.at>=first && sample.at<last)window.push_back(sample.age);
   check(!window.empty());std::sort(window.begin(),window.end());return window[window.size()/2];
  };
  const auto old_late=age(old,10'000'000'000LL,11'000'000'000LL);
  const auto recovered_late=age(recovered,10'000'000'000LL,11'000'000'000LL);
  std::printf("TRANSIENT_QUEUE Hz=%.1f old=%.3fms recovered=%.3fms improvement=%.3fms;every output ID/native appointment retained\n",1e9/p,old_late/1e6,recovered_late/1e6,(old_late-recovered_late)/1e6);
  check(old_late-recovered_late>=2*p);
  check(recovered_late<3*p);
  for(unsigned factor:{2U,3U,4U}) {
   const auto fast_stereo=transient_queue_model(p,true,factor,false,true);
   check(age(fast_stereo,10'000'000'000LL,11'000'000'000LL)<(factor+1)*p);
  }
  std::printf("FAST_STEREO_FIFO Hz=%.1f: normalized batch slots,125ms qualification,500us/24ms-per-second bounded steps; repeated transients; every output ID/native appointment retained PASS (model)\n",1e9/p);
  for(unsigned factor:{1U,3U,4U}) {
   const auto baseline=transient_queue_model(p,false,factor);
   const auto multiframe=transient_queue_model(p,true,factor);
   const auto before=age(baseline,10'000'000'000LL,11'000'000'000LL);
   const auto after=age(multiframe,10'000'000'000LL,11'000'000'000LL);
   check(before-after>=p);
   std::printf("MULTIFRAME_RECOVERY factor=%u Hz=%.1f old=%.3fms recovered=%.3fms; all output IDs/native appointments retained\n",factor,1e9/p,before/1e6,after/1e6);
  }
  for(unsigned factor:{1U,2U,4U}) {
   const auto baseline=transient_queue_model(p,false,factor);
   const auto aer=transient_queue_model(p,true,factor,true);
   const auto before=age(baseline,10'000'000'000LL,11'000'000'000LL);
   const auto after=age(aer,10'000'000'000LL,11'000'000'000LL);
   check(before-after>=p);
   std::printf("AER_BAND_FIFO factor=%u Hz=%.1f old=%.3f recovered=%.3fms;exact IDs/native slots retained\n",factor,1e9/p,before/1e6,after/1e6);
  }
  xrfg::IndependentSourcePhase phase;
  constexpr long long base=1'000'000'000;
  const auto gap_interval=static_cast<unsigned>(1'000'000'000LL/(2*p))+1;
  long long shift=0;
  for(unsigned n=0;n<1200;++n) {
   // Isolated zero-ready and idle samples every~1s used to reset the whole
   // 2s qualification. Native progress is otherwise full rate.
   const bool gap=n%gap_interval==0;
   const auto step=phase.observe(base+n*2*p,p,2,gap?0:2,3*p,2*n-n/gap_interval,0,n/gap_interval);
   check(step>=0 && step<=200'000);
   if(gap)check(!step);
   shift+=step;
  }
  check(phase.trimmed()==shift && shift>2*p); // no lifetime one-P lockout
  const auto before=phase.trimmed();
  check(!phase.observe(base+2500*p,p,2,2,3*p,2402,0,42)); // pause invalidates stale qualification
  check(phase.trimmed()==before);
  for(unsigned divisor:{0U,7U})check(!phase.observe(base+2600*p,p,divisor,4,4*p,2404,0,42));
  check(!phase.trimmed());
  for(unsigned ready:{0U,1U}) {
   phase.reset();
   for(unsigned n=0;n<1200;++n)check(!phase.observe(base+n*2*p,p,2,ready,3*p,2*n,0,0));
  }
  phase.reset();
  for(unsigned n=0;n<1200;++n)check(!phase.observe(base+n*2*p,p,2,2,3*p,2*n,n/8,0));
  phase.reset();
  for(unsigned n=0;n<1200;++n)check(!phase.observe(base+n*2*p,p,2,2,p/2+2'000'000,2*n,0,0));
 }
 std::puts("SOURCE_PHASE_RECOVERY 72/90/120Hz:repeated transient queues drain with no extra native misses or lost IDs;500ms evidence,8ms/s,200us steps,two-ready/current-loss/pause/overload veto PASS (model,not game)");
}
void batch_deadline_tests() {
 for(const long long p:{8'333'333LL,11'111'111LL,13'888'889LL})for(unsigned factor:{2U,3U,4U}) {
  constexpr long long base=1'000'000'000;
  xrfg::IndependentBatchDeadlines slots;
  long long tail=0;
  for(unsigned n=0;n<500;++n) {
   // Source jitter either side of the native rounding boundary produces
   // factor-1/factor+1 jumps despite a constant average source cadence.
   const auto candidate=base+n*factor*p+(n%2?0:p);
   const auto first=slots.claim(candidate,p,factor);
   check(!tail || first>=tail+p);
   check(first==base+n*factor*p+p); // no accumulated artificial slot drift
   tail=first+(factor-1)*p;
  }
  const auto after_loading=tail+100*p;
  check(slots.claim(after_loading,p,1)==after_loading);
  check(slots.claim(after_loading+p,p,factor)==after_loading+p); // prime reserves one output
  slots.reset();check(slots.claim(base,p,factor)==base);
 }
 // PID47564: previous real and next synthetic both had this same due time.
 // The synthetic completed0.605ms late, within the5.556ms tolerance, but its
 // first available native cycle was11.186ms late. It was falsely discarded.
 constexpr long long p=11'111'128,prior_first=260272992257280;
 const auto collision=prior_first+p,first_native=260273014554400;
 xrfg::IndependentBatchDeadlines slots;
 check(slots.claim(prior_first,p,2)==prior_first);
 const auto corrected=slots.claim(collision,p,2);
 check(corrected==collision+p);
 check(xrfg::independent_expired(collision,first_native,0,p));
 check(!xrfg::independent_expired(corrected,first_native,0,p));
 check(slots.claim(260273036701792,p,2)==260273036701792);
 std::puts("BATCH_DEADLINES PID47564 collision negative/recovery;2X/3X/4X jitter,prime,pause,reset;distinct expiry slots without handoff waits PASS");
}
void stereo_recovery_tests() {
 for(const long long p:{8'333'333LL,11'111'111LL,13'888'889LL}) {
  constexpr long long base=1'000'000'000;
  const auto target=p/2+2'000'000;
  // One completed FIFO head, peer in native End. Full physical progress
  // continues after a transient, but the old two-pending rule cannot recover.
  const auto run=[&](bool enable) {
   xrfg::IndependentSourcePhase phase;
   xrfg::IndependentDeliveryReserve reserve;reserve.set_limit(4*p);
   reserve.observe(base+2*p,base,p);reserve.observe(base+2*p,base,p);
   check(reserve.reserve()==2*p);
   long long at=base,removed=0,first_zero=0;
   for(unsigned n=0;n<800;++n) {
    at+=2*p;
    const auto age=std::max(target,target+p-removed);
    const auto step=phase.observe(at,p,2,1,age,2*n,0,0,false,nullptr,enable);
    check(step>=0 && step<=(enable?500'000:200'000));
    removed+=step;
    // Apply the production age guard; two delivered physical outputs per
    // source keep the reserve learner's real-rate evidence independent.
    for(unsigned i=0;i<2;++i)if(age<=target) {
     const auto entered=at+i*p;
     const auto due=entered+p/2;
     reserve.delivered(entered-age,due+reserve.reserve(),entered,p,enable);
     if(!reserve.reserve() && !first_zero)first_zero=entered-base;
    }
   }
   if(enable)check(removed>=p && reserve.reserve()==0 && first_zero<2'500'000'000);
   else check(removed==0 && reserve.reserve()==2*p);
   return removed;
  };
  run(false);run(true);
  // R7-shaped stable S/R pair: ~6-7ms followed by that plus one refresh.
  // Counting the deliberate second slot keeps the old age above its guard
  // and drives needless phase corrections. Correct accounting must settle
  // without source cuts, and return2P allowance in under1.5 seconds.
  for(bool corrected:{false,true}) {
   xrfg::IndependentSourcePhase phase;
   xrfg::IndependentDeliveryReserve allowance;allowance.set_limit(4*p);
   allowance.observe(base+2*p,base,p);allowance.observe(base+2*p,base,p);
   long long smooth=0,first_zero=0;
   for(unsigned n=0;n<240;++n) {
    const auto entered=base+(n+1)*p;
    const auto baseline=p/2+700'000+std::int64_t(n%5)*20'000;
    const auto offset=n%2?p:0;
    const auto raw=baseline+offset;
    const auto age=xrfg::independent_queue_residence(entered,entered-raw,p,corrected?offset:0);
    smooth=smooth?smooth+(age-smooth)/16:age;
    if(smooth<=target)allowance.delivered(entered-raw,entered+150'000+allowance.reserve(),entered,p,corrected);
    if(!allowance.reserve() && !first_zero)first_zero=entered-base;
    if(n%2) {
     const auto step=phase.observe(entered,p,2,1,smooth,n+1,0,0,false,nullptr,true);
     if(corrected)check(!step);
    }
   }
   if(corrected) {
    check(allowance.reserve()==0 && first_zero<1'500'000'000 && !phase.trimmed());
    std::printf("STABLE_BATCH_ACCOUNTING Hz=%.1f allowance reaches zero in %.3fms; no needless phase cuts PASS (model)\n",1e9/p,first_zero/1e6);
   }
   else check(allowance.reserve()>0 && phase.trimmed()>0);
  }
  check(xrfg::independent_queue_residence(base,base+p,p,p)==0);
  check(xrfg::independent_queue_residence(base+3*p,base,p,p)==2*p);
  check(xrfg::independent_queue_residence(base+3*p,base,p)==3*p);
  check(xrfg::independent_queue_residence(base+6*p,base,p,5*p)==p);
  // 5X and 6X pacing helpers honour divisors up to 6.
  {
   xrfg::IndependentSourceClock clock;
   const auto t0=clock.claim(base,p,6U);
   const auto t1=clock.claim(t0,p,6U);
   check(t1-t0==6*p);
   xrfg::IndependentBatchDeadlines batch;
   const auto d0=batch.claim(base,p,6U);
   const auto d1=batch.claim(base,p,6U);
   check(d1-d0==6*p);
   check(xrfg::independent_recovery_delay(6,6,p,0)==0);
   check(xrfg::independent_recovery_delay(8,6,p,0)==2*p);
   check(xrfg::independent_delivery_budget_available(0,0,6,6,0,p));
   check(!xrfg::independent_delivery_budget_available(0,0,7,6,0,p));
  }
  // Preserve current-frame safety even at the faster slope: a queued late
  // frame must remain eligible, and half-rate delivery cannot qualify cuts.
  for(bool half_rate:{false,true}) {
   xrfg::IndependentDeliveryReserve allowance;allowance.set_limit(4*p);
   allowance.observe(base+3*p,base,p);allowance.observe(base+3*p,base,p);
   long long entered=base;
   for(unsigned n=0;n<1000;++n) {
    entered+=(half_rate?2:1)*p;
    const auto due=half_rate?entered+p:entered-3*p;
    allowance.delivered(entered-p,due+allowance.reserve(),entered,p,true);
    check(!xrfg::independent_expired(due,entered,allowance.reserve(),p));
   }
   check(half_rate?allowance.reserve()==3*p:allowance.reserve()>3*p-p/2);
  }
  // Disabled/invalid multipliers retain the existing policy.
  for(unsigned factor:{1U,7U}) {
   xrfg::IndependentSourcePhase old_policy,opted;
   for(unsigned n=0;n<500;++n) {
    const auto at=base+n*factor*p;
    check(old_policy.observe(at,p,factor,1,3*p,n*factor,0,0)==
          opted.observe(at,p,factor,1,3*p,n*factor,0,0,false,nullptr,true));
   }
  }
  // No chase inside ordinary copy/refresh jitter, even with many pending
  // copies. Only completed heads count; empty and losing cadence veto cuts.
  for(unsigned count:{0U,1U}) {
   xrfg::IndependentSourcePhase phase;
   for(unsigned n=0;n<500;++n)
    check(!phase.observe(base+n*2*p,p,2,count,target+p/8,2*n,0,0,false,nullptr,true));
  }
  for(bool idle:{false,true}) {
   xrfg::IndependentSourcePhase phase;
   for(unsigned n=0;n<500;++n)
    check(!phase.observe(base+n*2*p,p,2,1,3*p,2*n,idle?0:n,idle?n:0,false,nullptr,true));
  }
  // Disarm on a new loss or mode change; do not reuse old qualification.
  xrfg::IndependentSourcePhase phase;
  for(unsigned n=0;n<100;++n)phase.observe(base+n*2*p,p,2,1,3*p,2*n,0,0,false,nullptr,true);
  check(phase.trimmed()>0);
  check(!phase.observe(base+200*p,p,2,1,3*p,200,1,0,false,nullptr,true));
  check(!phase.observe(base+202*p,p,2,1,3*p,202,1,0));
  check(phase.trimmed()==0);
  // Fast native stereo and AER both permit one ready head, but must not
  // share qualification when switching between their different policies.
  for(unsigned n=0;n<100;++n)phase.observe(base+(300+n*2)*p,p,2,1,3*p,300+2*n,1,0,false,nullptr,true);
  check(phase.trimmed()>0);
  check(!phase.observe(base+500*p,p,2,1,3*p,500,1,0,true,nullptr,false));
  check(phase.trimmed()==0);
  std::printf("STEREO_RECOVERY Hz=%.1f: old single-head age/allowance remain; opted-in age recovers and allowance reaches zero; jitter/loss/mode controls PASS (model)\n",1e9/p);
  xrfg::IndependentDeliveryReserve switched;switched.set_limit(4*p);
  switched.observe(base+3*p,base,p);switched.observe(base+3*p,base,p);
  for(unsigned n=1;n<=24;++n) {
   const auto at=base+n*p;switched.delivered(at-p,at+p+switched.reserve(),at,p,true);
  }
  const auto held=switched.reserve();check(held>0 && held<3*p);
  for(unsigned n=25;n<=32;++n) {
   const auto at=base+n*p;switched.delivered(at-p,at+p+switched.reserve(),at,p);
   check(switched.reserve()==held); // default needs its own500ms evidence
  }
 }
}
void automatic_buffer_tests() {
 check(xrfg::kIndependentMaximumReserveFrames==4);
 for(auto p:{8'333'333LL,11'111'111LL,13'888'889LL}) {
  const long long start=1'000'000'000;
  xrfg::IndependentDeliveryReserve automatic;automatic.set_limit(3*p);
  automatic.observe(start+2*p,start,p);check(!automatic.reserve());
  automatic.observe(start+2*p,start,p);check(automatic.reserve()==2*p);
  automatic.observe(start+5*p,start+2*p,p);
  automatic.observe(start+5*p,start+2*p,p);check(automatic.reserve()==3*p);
  automatic.take_refill();
  // Provider failure, priming and idle/replay produce no successful receipt:
  // neither FPS equality nor elapsed wall time alone authorizes a reduction.
  for(int i=0;i<1000;++i)automatic.observe(start,start+3*p,p);
  check(automatic.reserve()==3*p);
  long long at=start,first_reduction=0;
  for(int i=0;i<120;++i) {
   at+=p;const auto before=automatic.reserve();
   automatic.delivered(at-p,at+p,at,p);
   const auto change=before-automatic.reserve();
   check(change>=0 && change<=200'000 && change<=p*8/1000);
   if(change && !first_reduction)first_reduction=at;
   if(at-start<500'000'000LL)check(!change);
  }
  check(first_reduction>=start+500'000'000LL && first_reduction<start+750'000'000LL && automatic.reserve()>0 && automatic.reserve()<3*p);
  check(3*p-automatic.reserve()<=(at-start-500'000'000LL)*8/1000+200'000);
  // Losing spare readiness, or a slow native presenter, immediately vetoes
  // further shrinkage even though images still count as delivered.
  const auto held=automatic.reserve();
  for(int i=0;i<2500;++i) {
   at+=p;automatic.delivered(at,at,at,p);
  }
  check(automatic.reserve()==held);
  for(int i=0;i<2500;++i) {
   at+=p;automatic.delivered(at-p,at,at+p/2,p);
  }
  check(automatic.reserve()==held);
  // New deadline loss cancels a previously qualified downward ramp.
  automatic.observe(at+p,at,p);
  for(int i=0;i<10;++i){at+=p;automatic.delivered(at-p,at+p,at,p);}
  check(automatic.reserve()==held);
  // A loading pause keeps the last good margin. It cannot cause a large
  // latency cut, and the first post-pause delivery starts a fresh hold.
  automatic.observe(at+20*p,at,p);check(automatic.reserve()==held);
  at+=20'000'000'000LL;automatic.delivered(at-p,at+p,at,p);
  check(automatic.reserve()==held);
  automatic.observe(at+2*p,at,p);automatic.observe(at+2*p,at,p);
  check(automatic.reserve()<=3*p);
  xrfg::IndependentDeliveryReserve four;four.set_limit(xrfg::kIndependentMaximumReserveFrames*p);
  check(!four.reserve());
  four.observe(start+3*p,start,p);four.observe(start+3*p,start,p);
  check(four.reserve()==3*p);
  four.observe(start+4*p,start+four.reserve(),p);
  four.observe(start+4*p,start+four.reserve(),p);
  check(four.reserve()==4*p && four.take_refill()==4*p);
  for(int n=0;n<10;++n)four.observe(start+8*p,start+four.reserve(),p);
  check(four.reserve()==4*p);
  // A fast recovery may approach an already-queued frame's expiry boundary,
  // but must stop before invalidating that frame. Margin alone cannot remove
  // the queue's age: a changed source phase has to recover the rest.
  xrfg::IndependentDeliveryReserve queued;queued.set_limit(4*p);
  queued.observe(start+3*p,start,p);queued.observe(start+3*p,start,p);
  check(queued.reserve()==3*p);queued.take_refill();
  long long now=start;
  for(int n=0;n<2000;++n) {
   now+=p;
   const auto due=now-3*p;
   queued.delivered(now-p,due+queued.reserve(),now,p);
   check(!xrfg::independent_expired(due,now,queued.reserve(),p));
  }
  check(queued.reserve()<3*p && queued.reserve()>3*p-p/2);
  // Half-rate output is not evidence for reducing latency even if each
  // delivered frame was ready early. Idle time cannot qualify recovery.
  xrfg::IndependentDeliveryReserve half;half.set_limit(3*p);
  half.observe(start+3*p,start,p);half.observe(start+3*p,start,p);
  for(int n=0;n<2000;++n){now+=2*p;half.delivered(now-p,now+p,now,p);}
  check(half.reserve()==3*p);
 }
 std::puts("AUTO_BUFFER 72/90/120Hz: deadline rise/cap3P,successful receipts only,500ms evidence,8ms-per-second slew,late-presenter veto,pause hold PASS");
}

void aer_copy_overlap_tests() {
 for(const long long p:{8'333'333LL,11'111'111LL,13'888'889LL})for(unsigned divisor:{1U,2U,4U}) {
  xrfg::IndependentSourcePhase prior,corrected;
  constexpr long long base=1'000'000'000;
  const auto target=p/2+2'000'000;
  long long at=base;
  std::uint64_t delivered=0;
  for(unsigned n=0;n<1200;++n) {
   at+=divisor*p;delivered+=divisor;
   const unsigned prepared=n%5?1:0,pending=2+n%2;
   const auto age=target+p/8+(n%7)*p/128;
   const auto old_step=prior.observe(at,p,divisor,pending,age,delivered,0,0);
   const auto step=corrected.observe(at,p,divisor,
       xrfg::independent_phase_ready_count(true,pending,prepared),age,delivered,0,0,true);
   check(old_step>=0 && !step);
  }
  check(prior.trimmed()>p && corrected.trimmed()==0);
  // Model the owner's missed low-latency equilibrium: one completed head,
  // peer already owned by native End; two-ready gating cannot recover it.
  xrfg::IndependentSourcePhase strict;
  const auto before=corrected.trimmed();
  for(unsigned n=0;n<1200;++n) {
   at+=divisor*p;delivered+=divisor;
   const auto age=target+p-(corrected.trimmed()-before);
   check(!strict.observe(at,p,divisor,1,age,delivered,0,0));
   const auto step=corrected.observe(at,p,divisor,1,age,delivered,0,0,true);
   check(step>=0 && step<=200'000);
  }
  check(corrected.trimmed()-before>=p && strict.trimmed()==0);
  const auto settled=corrected.trimmed();
  // V1022 kept shifting inside normal residence jitter. Once recovered,
  // the AER band holds phase here even with two ready heads.
  for(unsigned n=0;n<1200;++n) {
   at+=divisor*p;delivered+=divisor;
   check(!corrected.observe(at,p,divisor,1+n%2,target+p/8+(n%7)*p/128,delivered,0,0,true));
  }
  check(corrected.trimmed()==settled);
  for(unsigned n=0;n<1200;++n) {
   at+=divisor*p;delivered+=divisor;
   check(!corrected.observe(at,p,divisor,0,3*p,delivered,0,0,true));
  }
  check(corrected.trimmed()==settled);
  // A later genuine backlog re-arms; no lifetime recovery cap.
  for(unsigned n=0;n<1200;++n) {
   at+=divisor*p;delivered+=divisor;
   const auto age=target+p-(corrected.trimmed()-settled);
   corrected.observe(at,p,divisor,1,age,delivered,0,0,true);
  }
  check(corrected.trimmed()-settled>=p);
  for(std::size_t pending=0;pending<8;++pending)for(std::size_t prepared=0;prepared<=pending;++prepared)
   check(xrfg::independent_phase_ready_count(false,pending,prepared)==pending);
  std::printf("AER_BAND Hz=%.1f divisor=%u one-ready recovery %.3fms;settled band/zero-ready hold;later backlog re-arms;stereo unchanged\n",
      1e9/p,divisor,(settled-before)/1e6);
 }
 // IndependentLocateTimeGuard: prevent backwards locate_views/locate_space
 // poses after EndFrame when pipelined apps (e.g. UEVR) slip -1P backwards.
 {
  xrfg::IndependentLocateTimeGuard guard;
  constexpr std::int64_t period=9'993'750;
  constexpr std::int64_t t0=6'849'106'463'303LL;
  bool clamped=false;
  // Monotonic progression is a strict no-op.
  guard.observe_wait(t0,period);
  check(guard.clamp_locate_views(t0,clamped)==t0 && !clamped);
  check(guard.map_locate_space(t0)==t0);
  guard.observe_end(t0);
  // UEVR 4-frame sawtooth: W2+1P submitted, W3 waited, then W2 (-1P) requested.
  const std::int64_t w2=t0+47'803'912;
  const std::int64_t w2_plus_p=w2+period;
  const std::int64_t w3=w2+26'385'886;
  guard.observe_wait(w2,period);
  check(guard.clamp_locate_views(w2_plus_p,clamped)==w2_plus_p && !clamped);
  guard.observe_end(w2_plus_p);
  guard.observe_wait(w3,period);
  // Backwards request w2 (< w2_plus_p) lifts to max(end_floor, latest_wait) = w3.
  check(guard.clamp_locate_views(w2,clamped)==w3 && clamped);
  // Exact-matching locate_space stays locked to HMD; historical velocity query untouched.
  check(guard.map_locate_space(w2)==w3);
  check(guard.map_locate_space(w2-period)==w2-period);
  // Repeated locate_views for the same frame stays frozen on w3 even after w4 arrives.
  const std::int64_t w4=w3+26'629'906;
  guard.observe_wait(w4,period);
  check(guard.clamp_locate_views(w2,clamped)==w3 && clamped);
  // Next monotonic frame clears the active remap.
  check(guard.clamp_locate_views(w4,clamped)==w4 && !clamped);
  check(guard.map_locate_space(w2)==w2);
  guard.observe_end(w4);
  // Distant stale query (> 4 * period behind) is never clamped.
  check(guard.clamp_locate_views(w4-5*period,clamped)==w4-5*period && !clamped);
  // Bogus far-future EndFrame time (> last_wait + 2 * period) does not latch floor.
  guard.observe_end(w4+10*period);
  check(guard.last_end_time()==w4);
  // Reset clears floor and remap cleanly.
  guard.reset();
  check(guard.last_end_time()==0);
  check(guard.clamp_locate_views(w2,clamped)==w2 && !clamped);
  std::printf("LOCATE_TIME_GUARD monotonic=noop;backwards_slip=lifted;same_frame_frozen=1;space_exact_match=1;stale_bypass=1\n");
 }
}
