#pragma once

namespace xrfg {
// Mark the original native output for its actual consumer. AER suppresses
// reconstruction, but Hybrid and native FG still need exact colour identity.
constexpr bool luke_origin_marker_requested(bool framegen_enabled,bool saved_aer,
    int reconstruction_mode,int generation_mode,bool hybrid,int rife_model,int rife_anti_shimmer=0) noexcept {
    if(framegen_enabled && saved_aer)
        return (rife_model<0 && (generation_mode==1 || generation_mode==2 || hybrid)) ||
            (rife_model>=0 && rife_anti_shimmer>=2);
    return reconstruction_mode!=0;
}
}
