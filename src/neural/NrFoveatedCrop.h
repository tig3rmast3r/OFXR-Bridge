#pragma once

#include <algorithm>

namespace DlssNr {

struct NrFoveatedSubrectEyeInputs {
    unsigned int colorX{};
    unsigned int colorWidth{};
    unsigned int colorTextureWidth{};
    unsigned int colorTextureHeight{};
    unsigned int depthX{};
    unsigned int depthWidth{};
    unsigned int depthTextureWidth{};
    unsigned int depthTextureHeight{};
    unsigned int outputX{};
    unsigned int outputWidth{};
    unsigned int outputTextureWidth{};
    unsigned int outputTextureHeight{};
    unsigned int motionX{};
    unsigned int motionWidth{};
    unsigned int motionTextureWidth{};
    unsigned int motionTextureHeight{};
    unsigned int colorHeight{};
    unsigned int depthHeight{};
    unsigned int outputHeight{};
    unsigned int motionHeight{};
};

// Detects whether a single-eye DLSS subrect lies in the left (0) or right (1)
// half of a double-wide side-by-side atlas. Returns -1 when no double-wide SBS
// atlas is detected (preserving explicit per-eye stream identity on separate
// per-eye textures, including dynamic-resolution pooled render targets).
[[nodiscard]] inline int DetectSbsAtlasSubrectEye(const NrFoveatedSubrectEyeInputs& in) noexcept {
    // Any subrect starting at or past one full view width is unambiguously the
    // right eye of a side-by-side atlas.
    if ((in.colorWidth > 0u && in.colorX >= in.colorWidth) ||
        (in.outputWidth > 0u && in.outputX >= in.outputWidth) ||
        (in.depthWidth > 0u && in.depthX >= in.depthWidth) ||
        (in.motionWidth > 0u && in.motionX >= in.motionWidth)) {
        return 1;
    }
    // Otherwise only claim left eye (0) when the backing texture itself is a
    // double-wide SBS surface: width >= 2 * viewWidth, without matching height
    // doubling (which distinguishes SBS atlases — including portrait-eye SBS
    // such as 4992x2688 — from dynamic-resolution pooled single-eye targets).
    const auto is_sbs_left = [](unsigned int x, unsigned int w, unsigned int h,
                                unsigned int texW, unsigned int texH) noexcept -> bool {
        if (w == 0u || texH == 0u || texW < w * 2u || x >= w) return false;
        if (h > 0u) {
            return static_cast<unsigned long long>(texW) * h * 10ull >=
                   static_cast<unsigned long long>(texH) * w * 18ull;
        }
        return static_cast<unsigned long long>(texW) * 2ull >=
               static_cast<unsigned long long>(texH) * 3ull;
    };
    if (is_sbs_left(in.colorX, in.colorWidth, in.colorHeight, in.colorTextureWidth, in.colorTextureHeight) ||
        is_sbs_left(in.outputX, in.outputWidth, in.outputHeight, in.outputTextureWidth, in.outputTextureHeight) ||
        is_sbs_left(in.depthX, in.depthWidth, in.depthHeight, in.depthTextureWidth, in.depthTextureHeight) ||
        is_sbs_left(in.motionX, in.motionWidth, in.motionHeight, in.motionTextureWidth, in.motionTextureHeight)) {
        return 0;
    }
    return -1;
}

// Resolves physical eye (0 = Left, 1 = Right) for foveated NR.
// Priority:
// 1) Double-wide SBS atlas subrect offset (authoritative even when a game swaps
//    NGX handles between eyes mid-session).
// 2) Explicit caller eye hint (from Post-Tonemap OpenXR eye or NGX stream_eye registry).
// 3) Fallback stream-eye lookup, defaulting to unresolvedFallback (0 by default,
//    or -1 when the caller follows up with PickNrAutoEyeSlot).
[[nodiscard]] inline int ResolveNrFoveatedEye(
    const NrFoveatedSubrectEyeInputs& subrects,
    int explicitEye,
    int fallbackMappedEye = -1,
    int unresolvedFallback = 0) noexcept {
    const int sbsEye = DetectSbsAtlasSubrectEye(subrects);
    if (sbsEye == 0 || sbsEye == 1) return sbsEye;
    if (explicitEye == 0 || explicitEye == 1) return explicitEye;
    if (fallbackMappedEye == 0 || fallbackMappedEye == 1) return fallbackMappedEye;
    return (unresolvedFallback == 0 || unresolvedFallback == 1) ? unresolvedFallback : -1;
}

// Returns true when an OpenXR swapchain with unknown single-eye identity is a
// double-wide side-by-side stereo surface that Post-Tonemap NR should split
// into independent Left (eye 0) and Right (eye 1) passes.
[[nodiscard]] inline bool ShouldSplitPostTonemapSbs(
    int physicalEye,
    unsigned int swapchainWidth,
    unsigned int swapchainHeight,
    bool knownProjectionSbs = false) noexcept {
    return physicalEye < 0 &&
           swapchainHeight >= 256u &&
           (swapchainWidth % 2u) == 0u &&
           (knownProjectionSbs || swapchainWidth >= swapchainHeight * 2u);
}

inline constexpr unsigned int kPostTonemapHandleBase = 0xF0000000u;

[[nodiscard]] inline bool IsPostTonemapHandleId(unsigned int handleId) noexcept {
    return handleId >= kPostTonemapHandleBase;
}

struct NrAutoEyeSlotEntry {
    unsigned int handleId{};
    int eye{-1};
    unsigned int fullW{};
    unsigned int fullH{};
};

// Chooses an eye slot (0 = Left, 1 = Right) for a newly observed non-SBS NR
// handle when neither SBS subrect offsets nor OpenXR exact stream-eye matching
// supplied an eye (e.g. dual-handle Native Stereo games such as RE4 / UEVR FF7
// rendering separate per-eye intermediate textures at subrect (0, 0)).
// Mirrors xrfg::foveated::common::pick_auto_eye_slot so Foveated NR and
// Foveated DLSS always pair sibling handles onto opposite eyes.
template <typename Entries>
[[nodiscard]] inline int PickNrAutoEyeSlot(
    const Entries& entries,
    unsigned int handleId,
    unsigned int fullW,
    unsigned int fullH,
    int& nextAutoEye) noexcept {
    bool eye0Used = false;
    bool eye1Used = false;
    for (const auto& entry : entries) {
        if (entry.handleId == handleId) continue;
        if (IsPostTonemapHandleId(entry.handleId)) continue;
        if (entry.fullW != fullW || entry.fullH != fullH) continue;
        if (entry.eye == 0) eye0Used = true;
        else if (entry.eye == 1) eye1Used = true;
    }
    int chosen = 0;
    if (!eye0Used && eye1Used) {
        chosen = 0;
    } else if (eye0Used && !eye1Used) {
        chosen = 1;
    } else if (!eye0Used && !eye1Used) {
        chosen = 0;
    } else {
        chosen = nextAutoEye & 1;
    }
    nextAutoEye = (chosen + 1) & 1;
    return chosen;
}

// Compute shader CompareSplit for VR Side-by-side (mode 1) or Wipe (mode 2),
// anchored to each eye's static straight-ahead optical center so canted/asymmetric
// HMDs (e.g. Pimax) fuse the divider at visual center instead of splitting apart.
// When foveated NR is active, transforms the full-eye split X into crop-local UV
// so the divider stays fixed in head space even under Dynamic eye tracking; returns
// -1.0f / 2.0f when the split lies wholly left/right of the crop so no stray 1-px
// divider line is drawn on the crop border.
[[nodiscard]] inline float ComputeNrCompareSplit(
    unsigned int compareMode,
    float userSplit,
    float eyeOpticalU,
    bool eyeOpticalValid,
    bool foveaActive,
    unsigned int foveaX,
    unsigned int foveaW,
    unsigned int fullW) noexcept {
    const float centerU = eyeOpticalValid ? std::clamp(eyeOpticalU, 0.05f, 0.95f) : 0.5f;
    const float clampedUser = std::clamp(userSplit, 0.0f, 1.0f);
    const float fullEyeSplit = (compareMode == 1u)
        ? centerU
        : std::clamp(centerU + (clampedUser - 0.5f), 0.0f, 1.0f);
    if (!foveaActive || foveaW == 0u || fullW == 0u) {
        return fullEyeSplit;
    }
    const float splitPx = fullEyeSplit * static_cast<float>(fullW);
    const float localU = (splitPx - static_cast<float>(foveaX)) / static_cast<float>(foveaW);
    if (localU <= 0.0f) return -1.0f;
    if (localU >= 1.0f) return 2.0f;
    return localU;
}

} // namespace DlssNr
