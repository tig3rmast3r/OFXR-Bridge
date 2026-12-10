#include "NrBeforeSrContract.h"
#include "NrFoveatedCrop.h"
#include "NrGuideRegion.h"
#include "NrSubmissionLedger.h"
#include "NrHistoryContract.h"
#include "NrForwarderContract.h"
#include "NrRetirementCadence.h"
#include <cstdio>
#include <vector>

int main() {
    unsigned checks=0,failures=0;
    auto check=[&](bool result,const char* label){++checks;if(!result){++failures;printf("FAIL %s\n",label);}};
    using namespace DlssNr;
    check(GuideFits({3,2,7,5},12,8)&&!GuideFits({3,2,10,5},12,8),"independent private guide ROI stays in bounds");
    check(!GuideFits({0,0,0,5},12,8)&&!GuideFits({~0u,0,2,2},12,8),"empty and overflow guide rectangles rejected");
    for(unsigned percent:{100u,75u,50u,25u}) {
        check(GuideScale(1280.f,1280u*percent/100u,1280)==float(1280u*percent/100u),"low-resolution MV units match supplied working guide");
        check(GuideScale(1920.f,1280u*percent/100u,1920)==float(1280u*percent/100u),"high-resolution MV units scale independently of colour size");
        check(GuideScale(720.f,720u*percent/100u,720)==float(720u*percent/100u),"Y scale remains independent of X");
    }
    auto padded=BeforeSrExtent({1280,720},true,{1920,1080},{1920,1080});
    check(padded.width==1280&&padded.height==720,"active render extent survives padded allocation");
    auto partial=BeforeSrExtent({1280,0},false,{1600,900},{1920,1080});
    check(partial.width==1600&&partial.height==900,"partial subrect does not invent dimensions");
    check(!FitsBeforeSr({1921,1080},1920,1080),"out of allocation extent rejected");
    const auto display=DeclaredOutputExtent({3276,3000},{3280,3000});
    check(display.width==3276 && display.height==3000 && GuideFits({0,0,display.width,display.height},3276,3000),
        "DetNoir full-resolution motion follows declared output,not four-pixel padding");
    check(DeclaredOutputExtent({0,3000},{3280,3000}).width==3280,
        "partial output declaration falls back as a pair");
    const auto invalidDisplay=DeclaredOutputExtent({3281,3000},{3280,3000});
    check(!GuideFits({0,0,invalidDisplay.width,invalidDisplay.height},3280,3000),
        "invalid complete output declaration remains refused,never silently clipped");
    check(NrResetWithSource(true,true,0),"source zero cannot clear local reset");
    check(NrResetWithSource(false,true,1),"source reset preserved");
    check(!NrResetWithSource(false,false,1),"unavailable source reset not fabricated");
    check(!NrFenceRetired(~uint64_t{0},7),"removed device is not retirement");
    check(!NrFenceRetired(6,7)&&NrFenceRetired(7,7),"exact fence retirement");
    NrSubmissionLedger ledger;int first{},second{};
    auto old=ledger.Record(11,&first);auto detached=ledger.Detach(&first);
    check(detached.size()==1&&detached[0].recording==old.recording,"detach owns old recording before submission");
    auto next=ledger.Record(11,&first);
    check(!ledger.Complete(old),"reset list cannot complete new recording with stale receipt");
    check(ledger.Complete(next),"matching recording completes once");
    check(!ledger.Complete(next),"duplicate completion rejected");
    auto eye0=ledger.Record(20,&first);auto eye1=ledger.Record(21,&second);
    check(ledger.Complete(eye0)&&ledger.Complete(eye1),"same size eyes retain separate histories");
    auto retired=ledger.Record(30,&first);ledger.Forget(30);auto recreated=ledger.Record(30,&first);
    check(!ledger.Complete(retired)&&ledger.Complete(recreated),"handle recreation rejects prior receipt");
    auto cleared=ledger.Record(31,&first);ledger.Clear();auto fresh=ledger.Record(31,&first);
    check(fresh.recording>cleared.recording&&!ledger.Complete(cleared),"shutdown does not recycle recording serial");
    auto lifetime=std::make_shared<int>(73);std::weak_ptr<int> weak=lifetime;
    auto owned=ledger.Record(40,&second,lifetime);lifetime.reset();ledger.Forget(40);
    auto owned_detached=ledger.Detach(&second);
    check(!weak.expired()&&owned_detached.size()==1&&
        *std::static_pointer_cast<int>(owned_detached[0].lifetime)==73,
        "detached receipt retains exact resource token after native handle retired");
    owned={};owned_detached.clear();
    check(weak.expired(),"retired detached recording releases ownership without frame delay");
    check(nr_forwarder::complete(0x7f)&&!nr_forwarder::complete(0x6f),"complete exact forwarder ABI required");
    NrRetirementCadence cadence;cadence.Observe(3,true,false,false);cadence.Observe(8,false,true,true);
    check(cadence.calls==2&&cadence.waits==1&&cadence.skipped==1&&cadence.pending==1&&
        cadence.totalMs==11&&cadence.maximumMs==8,"bounded retirement diagnostics");
    // Foveated NR SBS atlas subrect & eye resolution contracts
    NrFoveatedSubrectEyeInputs steamLeft{};
    steamLeft.colorX=0;steamLeft.colorWidth=2808;steamLeft.colorTextureWidth=5616;steamLeft.colorTextureHeight=2708;
    NrFoveatedSubrectEyeInputs steamRight=steamLeft;steamRight.colorX=2808;
    check(DetectSbsAtlasSubrectEye(steamLeft)==0&&ResolveNrFoveatedEye(steamLeft,-1)==0,
        "SteamVR SBS left subrect resolves to eye 0");
    check(DetectSbsAtlasSubrectEye(steamRight)==1&&ResolveNrFoveatedEye(steamRight,-1)==1,
        "SteamVR SBS right subrect resolves to eye 1 even without explicit eye");
    // Pimax RoN 6648x3280 SBS (3322x3278 per eye, right starts at x=3324)
    NrFoveatedSubrectEyeInputs pimaxLeft{};
    pimaxLeft.colorX=0;pimaxLeft.colorWidth=3322;pimaxLeft.colorTextureWidth=6648;pimaxLeft.colorTextureHeight=3280;
    NrFoveatedSubrectEyeInputs pimaxRight=pimaxLeft;pimaxRight.colorX=3324;
    check(ResolveNrFoveatedEye(pimaxLeft,1)==0&&ResolveNrFoveatedEye(pimaxRight,0)==1,
        "SBS subrect overrides stale explicit eye after mid-session handle swap");
    // Separate per-eye non-SBS textures preserve explicit eye
    NrFoveatedSubrectEyeInputs perEye{};
    perEye.colorX=0;perEye.colorWidth=4124;perEye.colorTextureWidth=4124;perEye.colorTextureHeight=3304;
    check(DetectSbsAtlasSubrectEye(perEye)==-1&&ResolveNrFoveatedEye(perEye,1)==1&&ResolveNrFoveatedEye(perEye,0)==0,
        "separate per-eye textures use explicit stream eye");
    // Single-eye DRS pooled texture (texW >= 2*w but texW < 2*texH) must NOT be treated as SBS left
    NrFoveatedSubrectEyeInputs drsPooled{};
    drsPooled.colorX=0;drsPooled.colorWidth=1400;drsPooled.colorTextureWidth=3072;drsPooled.colorTextureHeight=2560;
    check(DetectSbsAtlasSubrectEye(drsPooled)==-1&&ResolveNrFoveatedEye(drsPooled,1)==1,
        "single-eye DRS pooled texture preserves right explicit eye");
    // 16:9 DRS pooled texture with height supplied (both W and H halved) must NOT be treated as SBS left
    NrFoveatedSubrectEyeInputs drsFlat16x9{};
    drsFlat16x9.colorX=0;drsFlat16x9.colorWidth=1920;drsFlat16x9.colorHeight=1080;
    drsFlat16x9.colorTextureWidth=3840;drsFlat16x9.colorTextureHeight=2160;
    check(DetectSbsAtlasSubrectEye(drsFlat16x9)==-1&&ResolveNrFoveatedEye(drsFlat16x9,1)==1,
        "16:9 single-eye DRS pooled texture preserves right explicit eye");
    // Portrait-eye SBS atlas (4992x2688 = 2x 2496x2688, where texW < 2*texH) resolves left/right
    NrFoveatedSubrectEyeInputs portraitSbsL{};
    portraitSbsL.colorX=0;portraitSbsL.colorWidth=2496;portraitSbsL.colorHeight=2688;
    portraitSbsL.colorTextureWidth=4992;portraitSbsL.colorTextureHeight=2688;
    NrFoveatedSubrectEyeInputs portraitSbsR=portraitSbsL;portraitSbsR.colorX=2496;
    check(DetectSbsAtlasSubrectEye(portraitSbsL)==0&&DetectSbsAtlasSubrectEye(portraitSbsR)==1,
        "portrait-eye 4992x2688 SBS atlas resolves left and right eyes");
    // Fallback chain when SBS and explicit eye are absent
    check(ResolveNrFoveatedEye({},-1,1)==1&&ResolveNrFoveatedEye({},-1,-1)==0&&
          ResolveNrFoveatedEye({},-1,-1,-1)==-1,
        "fallback mapped eye used before defaulting to eye 0 or unresolved -1");
    // Auto-eye slot pairing for dual-handle non-SBS Native Stereo (e.g. RE4 / UEVR FF7)
    {
        int nextAutoEye = 0;
        std::vector<NrAutoEyeSlotEntry> live;
        const int h8Eye = PickNrAutoEyeSlot(live, 8u, 1634u, 1759u, nextAutoEye);
        live.push_back({8u, h8Eye, 1634u, 1759u});
        const int h10Eye = PickNrAutoEyeSlot(live, 10u, 1634u, 1759u, nextAutoEye);
        live.push_back({10u, h10Eye, 1634u, 1759u});
        check(h8Eye == 0 && h10Eye == 1,
            "dual-handle non-SBS NR auto-slot pairs first handle to Eye 0 and sibling to Eye 1");
        // Replacing handle 8 while handle 10 remains on Eye 1 must reclaim Eye 0
        live.erase(live.begin());
        const int h16Eye = PickNrAutoEyeSlot(live, 16u, 1634u, 1759u, nextAutoEye);
        check(h16Eye == 0,
            "replacing left handle while right handle stays active reclaims Eye 0");
        // Post-tonemap synthetic handles and different resolutions do not block Eye 0
        std::vector<NrAutoEyeSlotEntry> otherStage{
            {0xF0000001u, 0, 1634u, 1759u},
            {10u, 0, 2451u, 2639u},
        };
        const int freshEye = PickNrAutoEyeSlot(otherStage, 12u, 1552u, 1671u, nextAutoEye);
        check(freshEye == 0,
            "post-tonemap handles and mismatched resolutions do not collide with auto-slot pairing");
    }
    // Post-tonemap SBS split detection (DI2 Native Stereo 8248x3304, RoN Pimax 9768x4820, and portrait SBS 4992x2688)
    check(ShouldSplitPostTonemapSbs(-1,8248,3304)&&ShouldSplitPostTonemapSbs(-1,9768,4820)&&
          ShouldSplitPostTonemapSbs(-1,4992,2688,true)&&!ShouldSplitPostTonemapSbs(-1,4992,2688,false),
        "double-wide and OpenXR-verified portrait SBS swapchains split into independent per-eye post-tonemap passes");
    check(!ShouldSplitPostTonemapSbs(0,4124,3304)&&!ShouldSplitPostTonemapSbs(1,4124,3304),
        "single-eye swapchains do not split");
    check(!ShouldSplitPostTonemapSbs(-1,4001,2000)&&!ShouldSplitPostTonemapSbs(-1,1920,1080)&&
          !ShouldSplitPostTonemapSbs(-1,512,200),
        "odd-width, flat 16:9, and tiny swapchains do not split");
    check(IsPostTonemapHandleId(0xF0000001u)&&IsPostTonemapHandleId(0xF0005D60u)&&
          !IsPostTonemapHandleId(0u)&&!IsPostTonemapHandleId(6u)&&!IsPostTonemapHandleId(8u),
        "post-tonemap synthetic view handles distinguished from NGX stream handles");
    // Optical-center-anchored CompareSplit (RoN Pimax 4884x4820 per eye: L=0.596, R=0.403)
    const float ronFullL = ComputeNrCompareSplit(1u, 0.5f, 0.596f, true, false, 0u, 4884u, 4884u);
    const float ronFullR = ComputeNrCompareSplit(1u, 0.5f, 0.403f, true, false, 0u, 4884u, 4884u);
    check(ronFullL > 0.595f && ronFullL < 0.597f && ronFullR > 0.402f && ronFullR < 0.404f,
        "full-eye VR side-by-side split anchors to each eye's canted optical center");
    const float ronFovL = ComputeNrCompareSplit(1u, 0.5f, 0.596f, true, true, 2176u, 1472u, 4884u);
    const float ronFovR = ComputeNrCompareSplit(1u, 0.5f, 0.403f, true, true, 1232u, 1472u, 4884u);
    check(ronFovL > 0.495f && ronFovL < 0.505f && ronFovR > 0.495f && ronFovR < 0.505f,
        "foveated VR side-by-side split centers inside each eye's foveal crop");
    // Dynamic eye-tracking crop shift (+80px) keeps divider pinned at the same head-space pixel
    const float shiftedFovL = ComputeNrCompareSplit(1u, 0.5f, 0.596f, true, true, 2256u, 1472u, 4884u);
    const float splitPx0 = 2176.0f + ronFovL * 1472.0f;
    const float splitPx1 = 2256.0f + shiftedFovL * 1472.0f;
    check(splitPx0 - splitPx1 > -1.0f && splitPx0 - splitPx1 < 1.0f,
        "dynamic gaze crop shift keeps compare divider stationary in head space");
    // When gaze shifts the crop wholly past the split, sentinel -1/2 suppresses edge divider artifact
    check(ComputeNrCompareSplit(1u, 0.5f, 0.596f, true, true, 3200u, 1472u, 4884u) < 0.0f &&
          ComputeNrCompareSplit(1u, 0.5f, 0.596f, true, true, 100u, 1472u, 4884u) > 1.5f,
        "out-of-crop compare split returns sentinel without stray border line");
    // Wipe offset shifts symmetrically from each eye's optical center
    const float wipeL = ComputeNrCompareSplit(2u, 0.35f, 0.596f, true, false, 0u, 4884u, 4884u);
    const float wipeR = ComputeNrCompareSplit(2u, 0.35f, 0.403f, true, false, 0u, 4884u, 4884u);
    check(wipeL > 0.445f && wipeL < 0.447f && wipeR > 0.252f && wipeR < 0.254f,
        "wipe slider offsets equally around each eye's optical center");
    printf("Neural rendering contracts: %u/%u passed\n",checks-failures,checks);return failures?1:0;
}
