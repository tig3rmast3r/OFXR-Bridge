#pragma once
#include <bit>
#include <cstdint>

namespace xrfg {
// Detects a guide producer that refreshes each eye's game guides only every
// other XR frame. UEVR's Alternate Framewarp (VR_RenderingMethod=3) renders
// one eye per game frame and warps the other, so an eye's DLSS motion/depth
// set repeats unchanged on its warped frames. Per-eye temporal pairs then
// alternate between fresh guides and reused ones (predecessor mismatch), and
// the fresh pairs' vectors span that eye's two-frame render interval rather
// than the one-frame pair. While latched, game-vector consumers fall back to
// optical flow for every pair instead of alternating.
class HalfRateGuideCadence {
public:
    enum class Change { none, entered, left };

    // reused: the current source carries the previous source's guide set
    // unchanged (same stream, epoch and serial for every eye).
    Change observe(bool reused) noexcept {
        history_ = static_cast<std::uint16_t>((history_ << 1U) | (reused ? 1U : 0U));
        if (observed_ < kWindow) ++observed_;
        if (!latched_ && observed_ >= kWindow &&
            std::popcount(static_cast<unsigned>(history_ & kWindowMask)) >= kEnterReuses) {
            latched_ = true;
            return Change::entered;
        }
        if (latched_ && history_ == 0U) { // 16 consecutive fresh pairs
            latched_ = false;
            return Change::left;
        }
        return Change::none;
    }
    [[nodiscard]] bool latched() const noexcept { return latched_; }

private:
    static constexpr unsigned kWindow = 8U;
    static constexpr unsigned kWindowMask = (1U << kWindow) - 1U;
    // One reused set in eight is a hitch; the AFW cadence produces four.
    static constexpr int kEnterReuses = 3;
    std::uint16_t history_{};
    unsigned observed_{};
    bool latched_{};
};
} // namespace xrfg
