// Mouse cursor fix for baked-in VR cursors (e.g. MSFS 2024):
// Uses HAM-border rejection and bi-directional min-neighborhood novelty so
// sub-pixel DLSS/TAA/MV edge shimmer vanishes while a real baked-in VR cursor
// stands out cleanly with known Frame-A vs Frame-B polarity. Keeps the top 32
// strongest compact blobs out of up to 128 candidates, pairs Frame-A -> Frame-B
// sprites (or slow overlapping shifts), erases ghosts with uncovered background,
// and composites the cursor at lerp(posA, posB, Fraction).

Texture2DArray<float4> PreviousFrame : register(t0);
Texture2DArray<float4> CurrentFrame : register(t1);
Texture2DArray<float2> GameMotionVectors : register(t2);
Texture2D<uint> CoarseGrid : register(t3);
ByteAddressBuffer Blobs : register(t4);

struct CursorTrack {
    uint valid;
    uint mode;
    uint blob_count;
    uint diag_packed;
    float2 posA_B;
    float2 posA_camB;
    float2 posB;
    float2 posB_camB;
    float2 half_extent;
    float confidence;
    float _pad0;
};

StructuredBuffer<CursorTrack> Tracks : register(t5);
ByteAddressBuffer GameDepthRegion : register(t6);
Texture2DArray<float2> InsetMotionVectors : register(t7);

RWTexture2D<uint> CoarseGridOut : register(u0);
RWByteAddressBuffer BlobsOut : register(u1);
RWStructuredBuffer<CursorTrack> TracksOut : register(u2);

SamplerState LinearClamp : register(s0);

cbuffer CursorFixParameters : register(b0) {
    uint Width;
    uint Height;
    uint Slice;
    uint EyeSlot;
    float4 TargetRect;
    float4 SourceRect;
    float4 TargetTangents;
    float4 SourceTangents;
    float4 TargetToSourceRotation;
    float4 SyntheticToCurrentRotation;
    float4 GameMotionRect;
    float4 MotionOutputRect;
    float2 GameMotionScale;
    float2 GameMotionJitterDelta;
    float2 MouseDelta;
    float Fraction;
    uint Flags;
    float Sensitivity;
    float MaxSizeFraction;
    float Tolerance;
    uint DebugFlags;
    float2 PrevCursorPos;
    float PrevCursorWeight;
    float StereoHintY;
};

static const uint kGridSize = 256u;
static const uint kMaxRawBlobs = 128u;
static const uint kMaxMatchBlobs = 16u;
static const uint kFlagSyntheticCamera = 1u;
static const uint kFlagHasGameMotion = 2u;
static const uint kFlagHasMouseDelta = 4u;
static const uint kFlagHasFoveatedInset = 8u;
static const uint kFlagFoveatedInsetOnly = 16u;

float3 rotate_by_quaternion(float4 q, float3 v) {
    float3 t = 2.0 * cross(q.xyz, v);
    return v + q.w * t + cross(q.xyz, t);
}

float4 conjugate_quaternion(float4 q) {
    return float4(-q.xyz, q.w);
}

struct MappedCoord {
    float2 coordinate;
    float valid;
};

MappedCoord map_target_to_source_q(
    float2 target_coord,
    float4 tgt_rect,
    float4 src_rect,
    float4 tgt_tan,
    float4 src_tan,
    float4 rot) {
    MappedCoord o;
    o.coordinate = target_coord;
    o.valid = 0.0;
    float2 uv = (target_coord - tgt_rect.xy + 0.5) / max(tgt_rect.zw, float2(1.0, 1.0));
    float3 dir;
    dir.x = lerp(tgt_tan.x, tgt_tan.y, uv.x);
    dir.y = lerp(tgt_tan.z, tgt_tan.w, uv.y);
    dir.z = -1.0;
    float3 sdir = rotate_by_quaternion(rot, dir);
    float span_x = src_tan.y - src_tan.x;
    float span_y = src_tan.w - src_tan.z;
    if (sdir.z < -1.0e-5 && abs(span_x) > 1.0e-5 && abs(span_y) > 1.0e-5) {
        float2 st = sdir.xy / (-sdir.z);
        float2 suv = float2((st.x - src_tan.x) / span_x, (st.y - src_tan.z) / span_y);
        o.coordinate = src_rect.xy + suv * src_rect.zw - 0.5;
        o.valid = (suv.x >= 0.0 && suv.x <= 1.0 && suv.y >= 0.0 && suv.y <= 1.0) ? 1.0 : 0.0;
    }
    return o;
}

MappedCoord map_source_to_target_q(
    float2 source_coord,
    float4 tgt_rect,
    float4 src_rect,
    float4 tgt_tan,
    float4 src_tan,
    float4 rot) {
    return map_target_to_source_q(
        source_coord, src_rect, tgt_rect, src_tan, tgt_tan, conjugate_quaternion(rot));
}

float2 current_to_output(float2 coord) {
    float2 out_coord = coord;
    if ((Flags & kFlagSyntheticCamera) != 0u) {
        MappedCoord m = map_source_to_target_q(
            coord, TargetRect, TargetRect, TargetTangents, TargetTangents, SyntheticToCurrentRotation);
        out_coord = m.coordinate;
    }
    return out_coord;
}

float2 output_to_current(float2 coord) {
    float2 out_coord = coord;
    if ((Flags & kFlagSyntheticCamera) != 0u) {
        MappedCoord m = map_target_to_source_q(
            coord, TargetRect, TargetRect, TargetTangents, TargetTangents, SyntheticToCurrentRotation);
        out_coord = clamp(m.coordinate, TargetRect.xy, TargetRect.xy + TargetRect.zw - 1.0);
    }
    return out_coord;
}

float4 sample_current(float2 coord) {
    float2 inv = 1.0 / max(float2(float(Width), float(Height)), float2(1.0, 1.0));
    float2 c = clamp(coord, TargetRect.xy, TargetRect.xy + TargetRect.zw - 1.0);
    return CurrentFrame.SampleLevel(LinearClamp, float3((c + 0.5) * inv, float(Slice)), 0.0);
}

float4 sample_previous(float2 coord) {
    float2 inv = 1.0 / max(float2(float(Width), float(Height)), float2(1.0, 1.0));
    float2 c = clamp(coord, SourceRect.xy, SourceRect.xy + SourceRect.zw - 1.0);
    return PreviousFrame.SampleLevel(LinearClamp, float3((c + 0.5) * inv, float(Slice)), 0.0);
}

bool is_pure_black(float3 rgb) {
    // True cleared HAM black is 0/255 (~0.0); 0.004 in linear/sRGB space equals
    // ~14/255 sRGB and falsely wipes out cursors over dark leather seats / footwells / pedals.
    return max(rgb.r, max(rgb.g, rgb.b)) <= 1.0e-5;
}

bool near_ham_border(float2 p, float2 a_coord, float pad_px) {
    // Hidden Area Mesh only lives around the outer lens periphery; never blank
    // dark cockpit shadows in the central 65% of the eye.
    float2 eye_uv = (p - TargetRect.xy + 0.5) / max(TargetRect.zw, float2(1.0, 1.0));
    float2 centered = eye_uv * 2.0 - 1.0;
    bool black = false;
    if (dot(centered, centered) >= 0.4225) {
        static const float2 kDirs[4] = {
            float2(1.0, 0.0), float2(-1.0, 0.0), float2(0.0, 1.0), float2(0.0, -1.0)
        };
        [loop] for (uint k = 0u; k < 4u; ++k) {
            float2 o = kDirs[k] * pad_px;
            if (is_pure_black(sample_current(p + o).rgb) || is_pure_black(sample_previous(a_coord + o).rgb)) {
                black = true;
            }
        }
    }
    return black;
}

bool pixel_in_rect(float2 pixel, float4 rect, out float2 uv) {
    uv = (pixel - rect.xy + 0.5) / max(rect.zw, float2(1.0, 1.0));
    return rect.z > 0.0 && rect.w > 0.0 && uv.x >= 0.0 && uv.x < 1.0 && uv.y >= 0.0 && uv.y < 1.0;
}

float2 inset_motion_for_uv(float2 iuv) {
    float4 mr = asfloat(GameDepthRegion.Load4(32u));
    float2 coordinate = mr.xy + iuv * mr.zw - 0.5;
    float2 maximum = mr.xy + mr.zw - 1.0;
    float2 bounded = clamp(coordinate, mr.xy, maximum);
    int2 tl = int2(floor(bounded));
    int2 br = min(tl + int2(1, 1), int2(maximum));
    float2 frac_v = bounded - float2(tl);
    int2 nearest = int2(frac_v.x < 0.5 ? tl.x : br.x, frac_v.y < 0.5 ? tl.y : br.y);
    float2 raw = InsetMotionVectors.Load(int4(nearest, 0, 0));
    if (!all(isfinite(raw))) raw = float2(0.0, 0.0);
    float4 so = asfloat(GameDepthRegion.Load4(64u));
    float2 ed = asfloat(GameDepthRegion.Load4(80u)).xy;
    float2 result = raw * so.xy + so.zw + iuv * ed;
    float mag = length(result);
    return mag > 2048.0 ? result * (2048.0 / mag) : result;
}

float2 game_motion_for_pixel(float2 pixel, out bool mv_present) {
    float2 out_mv = float2(0.0, 0.0);
    mv_present = false;
    if ((Flags & kFlagHasFoveatedInset) != 0u) {
        float4 inset_rect = asfloat(GameDepthRegion.Load4(16u));
        float2 iuv;
        if (pixel_in_rect(pixel, inset_rect, iuv)) {
            out_mv = inset_motion_for_uv(iuv);
            mv_present = true;
        }
    }
    if (!mv_present && (Flags & kFlagHasGameMotion) != 0u && (Flags & kFlagFoveatedInsetOnly) == 0u) {
        float2 uv = (pixel - MotionOutputRect.xy + 0.5) / max(MotionOutputRect.zw, float2(1.0, 1.0));
        float2 coord = GameMotionRect.xy + uv * GameMotionRect.zw - 0.5;
        float2 lo = GameMotionRect.xy;
        float2 hi = GameMotionRect.xy + GameMotionRect.zw - 1.0;
        float2 bounded = clamp(coord, lo, hi);
        int2 tl = int2(floor(bounded));
        int2 br = min(tl + int2(1, 1), int2(hi));
        float2 frac_v = bounded - float2(tl);
        int2 nearest = int2(frac_v.x < 0.5 ? tl.x : br.x, frac_v.y < 0.5 ? tl.y : br.y);
        float2 raw = GameMotionVectors.Load(int4(nearest, 0, 0));
        if (!all(isfinite(raw))) raw = float2(0.0, 0.0);
        float2 res = raw * GameMotionScale + GameMotionJitterDelta;
        float mag = length(res);
        out_mv = mag > 2048.0 ? res * (2048.0 / mag) : res;
        mv_present = true;
    }
    return out_mv;
}

float local_mv_pitch(float2 pixel) {
    float pitch = 1.0;
    bool in_inset = false;
    if ((Flags & kFlagHasFoveatedInset) != 0u) {
        float4 inset_rect = asfloat(GameDepthRegion.Load4(16u));
        float2 iuv;
        if (pixel_in_rect(pixel, inset_rect, iuv)) {
            float4 mr = asfloat(GameDepthRegion.Load4(32u));
            float2 ip = inset_rect.zw / max(mr.zw, float2(1.0, 1.0));
            pitch = max(ip.x, ip.y);
            in_inset = true;
        }
    }
    if (!in_inset && (Flags & kFlagHasGameMotion) != 0u && (Flags & kFlagFoveatedInsetOnly) == 0u) {
        float2 pp = MotionOutputRect.zw / max(GameMotionRect.zw, float2(1.0, 1.0));
        pitch = max(pp.x, pp.y);
    }
    return clamp(pitch, 1.0, 24.0);
}

float prev_cursor_dist(float2 pos) {
    float d = length(pos - PrevCursorPos);
    MappedCoord pc = map_source_to_target_q(
        PrevCursorPos, TargetRect, SourceRect, TargetTangents, SourceTangents, TargetToSourceRotation);
    if (pc.valid >= 0.5) {
        d = min(d, length(pos - pc.coordinate));
    }
    return d;
}

float temporal_bonus(float2 posA, float eye_dim) {
    float bonus = 0.0;
    if (PrevCursorWeight > 0.0) {
        float d = prev_cursor_dist(posA) / max(eye_dim, 1.0);
        bonus = PrevCursorWeight * 0.40 * (1.0 - smoothstep(0.08, 0.28, d));
    }
    return bonus;
}

MappedCoord prev_image_for_current(float2 p) {
    MappedCoord o;
    bool mv_present = false;
    float2 mv = game_motion_for_pixel(p, mv_present);
    if (mv_present) {
        float2 a = p + mv;
        float2 lo = SourceRect.xy - 0.5;
        float2 hi = SourceRect.xy + SourceRect.zw - 0.5;
        o.coordinate = a;
        o.valid = (a.x >= lo.x && a.y >= lo.y && a.x <= hi.x && a.y <= hi.y) ? 1.0 : 0.0;
    } else {
        o = map_target_to_source_q(
            p, TargetRect, SourceRect, TargetTangents, SourceTangents, TargetToSourceRotation);
    }
    return o;
}

float3 perceptual_rgb(float3 rgb) {
    return sqrt(max(rgb, float3(0.0, 0.0, 0.0)));
}

float perceptual_diff(float3 a, float3 b) {
    float3 d = abs(perceptual_rgb(a) - perceptual_rgb(b));
    return max(d.r, max(d.g, d.b));
}

float sample_disagreement(float2 p, out float4 colA, out float4 colB, out bool ok) {
    colB = sample_current(p);
    MappedCoord a = prev_image_for_current(p);
    ok = a.valid >= 0.5;
    colA = ok ? sample_previous(a.coordinate) : colB;
    return ok ? perceptual_diff(colA.rgb, colB.rgb) : 0.0;
}

// Jitter-immune novelty:
// Measures how strongly B(p) is absent from A's +-r_jit neighborhood (novelB)
// and how strongly A(a) is absent from B's +-r_jit neighborhood (novelA).
// Sub-pixel TAA/DLSS/MV shimmer on cockpit text/edges yields ~0 in both, while
// a baked-in cursor absent from the other frame stays high AND reports polarity!
void sample_novelty(
    float2 p,
    float detect_thresh,
    float r_jit,
    float ham_pad,
    out float novelA,
    out float novelB) {
    novelA = 0.0;
    novelB = 0.0;
    float4 colB = sample_current(p);
    if (is_pure_black(colB.rgb)) return;
    MappedCoord a = prev_image_for_current(p);
    if (a.valid < 0.5) return;
    float4 colA = sample_previous(a.coordinate);
    if (is_pure_black(colA.rgb)) return;

    float d0 = perceptual_diff(colA.rgb, colB.rgb);
    if (d0 <= detect_thresh) return;
    if (near_ham_border(p, a.coordinate, ham_pad)) return;

    float minB_vs_A = d0;
    float minA_vs_B = d0;
    static const float2 kOffsets[8] = {
        float2(0.5, 0.0), float2(-0.5, 0.0), float2(0.0, 0.5), float2(0.0, -0.5),
        float2(1.0, 0.0), float2(-1.0, 0.0), float2(0.0, 1.0), float2(0.0, -1.0)
    };
    [loop] for (uint k = 0u; k < 8u; ++k) {
        float2 o = kOffsets[k] * r_jit;
        float4 na = sample_previous(a.coordinate + o);
        float4 nb = sample_current(p + o);
        minB_vs_A = min(minB_vs_A, perceptual_diff(colB.rgb, na.rgb));
        minA_vs_B = min(minA_vs_B, perceptual_diff(colA.rgb, nb.rgb));
    }
    // Also check diagonals at full r_jit only if still above threshold.
    if (max(minB_vs_A, minA_vs_B) > detect_thresh) {
        static const float2 kDiag[4] = {
            float2(0.75, 0.75), float2(-0.75, 0.75), float2(0.75, -0.75), float2(-0.75, -0.75)
        };
        [loop] for (uint d = 0u; d < 4u; ++d) {
            float2 o = kDiag[d] * r_jit;
            float4 na = sample_previous(a.coordinate + o);
            float4 nb = sample_current(p + o);
            minB_vs_A = min(minB_vs_A, perceptual_diff(colB.rgb, na.rgb));
            minA_vs_B = min(minA_vs_B, perceptual_diff(colA.rgb, nb.rgb));
        }
    }
    novelA = minA_vs_B;
    novelB = minB_vs_A;
}

// Pack cell:
// bits 0..4: hits (0..16)
// bits 5..12: avg_d (0..255)
// bits 13..16: sub_cx (0..15)
// bits 17..20: sub_cy (0..15)
// bits 21..28: peak_d (0..255)
// bits 29..30: polarity (1 = novel in A, 2 = novel in B, 3 = mixed/overlap)
uint pack_cell(uint hits, float avg_d, float peak_d, float2 sub_c, uint polarity) {
    uint h = min(hits, 16u);
    uint ad = min(uint(saturate(avg_d) * 255.0 + 0.5), 255u);
    uint pd = min(uint(saturate(peak_d) * 255.0 + 0.5), 255u);
    uint cx = min(uint(saturate(sub_c.x) * 15.0 + 0.5), 15u);
    uint cy = min(uint(saturate(sub_c.y) * 15.0 + 0.5), 15u);
    return (h & 31u) | ((ad & 255u) << 5u) | ((cx & 15u) << 13u) | ((cy & 15u) << 17u) |
        ((pd & 255u) << 21u) | ((polarity & 3u) << 29u);
}

void unpack_cell(uint word, out uint hits, out float avg_d, out float peak_d, out float2 sub_c, out uint polarity) {
    hits = word & 31u;
    avg_d = float((word >> 5u) & 255u) / 255.0;
    sub_c = float2(float((word >> 13u) & 15u) / 15.0, float((word >> 17u) & 15u) / 15.0);
    peak_d = float((word >> 21u) & 255u) / 255.0;
    polarity = (word >> 29u) & 3u;
}

uint pack_diag(uint reject_reason, float err, float iou, float dir_cos) {
    uint r = reject_reason & 255u;
    uint eq = min(uint(saturate(err) * 255.0 + 0.5), 255u);
    uint iq = min(uint(saturate(iou) * 255.0 + 0.5), 255u);
    uint cq = min(uint(saturate((dir_cos + 1.0) * 0.5) * 255.0 + 0.5), 255u);
    return r | (eq << 8u) | (iq << 16u) | (cq << 24u);
}

float2 compute_max_half_px() {
    // Anchor MaxSizeFraction to a reference 115 deg FOV so a VR cursor with fixed
    // angular size (~1.5-3.0 deg) gets consistent pixel headroom across narrow FOVs,
    // wide FOVs, and non-square eyes, with a low-res pixel floor for fixed-pixel UI cursors.
    static const float kRefFovDeg = 115.0;
    static const float kRadToDeg = 57.2957795;
    float ang_half_deg = MaxSizeFraction * kRefFovDeg * 0.5;
    float floor_px = max(8.0, 26.0 * (MaxSizeFraction / 0.03));

    float2 max_half = TargetRect.zw * (MaxSizeFraction * 0.5);
    if (abs(TargetTangents.y - TargetTangents.x) > 1.0e-3) {
        float fov_x_deg = abs(atan(TargetTangents.y) - atan(TargetTangents.x)) * kRadToDeg;
        if (fov_x_deg >= 20.0 && fov_x_deg <= 179.0) {
            float px_per_deg_x = TargetRect.z / clamp(fov_x_deg, 40.0, 170.0);
            max_half.x = px_per_deg_x * ang_half_deg;
        }
    }
    if (abs(TargetTangents.w - TargetTangents.z) > 1.0e-3) {
        float fov_y_deg = abs(atan(TargetTangents.w) - atan(TargetTangents.z)) * kRadToDeg;
        if (fov_y_deg >= 20.0 && fov_y_deg <= 179.0) {
            float px_per_deg_y = TargetRect.w / clamp(fov_y_deg, 40.0, 170.0);
            max_half.y = px_per_deg_y * ang_half_deg;
        }
    }

    float2 hi_cap = max(TargetRect.zw * 0.12, float2(8.0, 8.0));
    float2 lo_floor = min(float2(floor_px, floor_px), hi_cap);
    return clamp(max_half, lo_floor, hi_cap);
}

float compute_small_scale(float res_scale) {
    return clamp(sqrt(res_scale), 0.85, 1.6);
}

float compute_r_jit(float mv_pitch, float res_scale, float base_px, float max_px) {
    // Sublinear sqrt(res_scale) floor + local render-to-output mv_pitch scaling:
    // absorbs DLSS/TAA/MV edge shimmer without expanding to 6-11 px at 5K-6K and erasing thin cursors.
    float floor_px = base_px * compute_small_scale(res_scale);
    float hi_px = max(floor_px, max_px);
    return clamp(max(floor_px, mv_pitch * 1.15), floor_px, hi_px);
}

// Stage 0: Build 256x256 jitter-immune & HAM-filtered novelty grid per eye.
[numthreads(8, 8, 1)]
void CursorDetectCS(uint3 id : SV_DispatchThreadID) {
    if (id.x == 0u && id.y == 0u) {
        BlobsOut.Store(0u, 0u);
        CursorTrack empty_track = (CursorTrack)0;
        empty_track.diag_packed = pack_diag(1u, 1.0, 0.0, 0.0);
        TracksOut[EyeSlot] = empty_track;
    }
    if (id.x >= kGridSize || id.y >= kGridSize) return;

    // Skip outermost ~3% eye border where lens masks / HAM curves live.
    if (id.x < 8u || id.x >= kGridSize - 8u || id.y < 8u || id.y >= kGridSize - 8u) {
        CoarseGridOut[id.xy] = 0u;
        return;
    }

    float2 cell_size = TargetRect.zw / float(kGridSize);
    float2 cell_origin = TargetRect.xy + float2(id.xy) * cell_size;
    float2 cell_center = cell_origin + 0.5 * cell_size;
    float eye_dim = max(TargetRect.z, TargetRect.w);
    float res_scale = max(eye_dim / 2000.0, 0.5);
    float detect_thresh = lerp(0.28, 0.08, saturate(Sensitivity));
    float mv_pitch = local_mv_pitch(cell_center);
    float r_jit = compute_r_jit(mv_pitch, res_scale, 2.0, 5.0);
    float ham_pad = 14.0 * compute_small_scale(res_scale);

    uint hits = 0u;
    float sum_d = 0.0;
    float sum_a = 0.0;
    float sum_b = 0.0;
    float peak_d = 0.0;
    float2 weighted_sub = float2(0.0, 0.0);

    [loop] for (uint sy = 0u; sy < 4u; ++sy) {
        [loop] for (uint sx = 0u; sx < 4u; ++sx) {
            float2 sub = (float2(float(sx), float(sy)) + 0.5) * 0.25;
            float2 p = cell_origin + sub * cell_size;
            float nA, nB;
            sample_novelty(p, detect_thresh, r_jit, ham_pad, nA, nB);
            float d = max(nA, nB);
            if (d > detect_thresh) {
                ++hits;
                sum_d += d;
                sum_a += nA;
                sum_b += nB;
                peak_d = max(peak_d, d);
                weighted_sub += sub * d;
            }
        }
    }

    float avg_d = hits > 0u ? (sum_d / float(hits)) : 0.0;
    float2 sub_c = sum_d > 1.0e-5 ? (weighted_sub / sum_d) : float2(0.5, 0.5);
    uint polarity = 0u;
    if (hits > 0u) {
        if (sum_a > sum_b * 1.25) polarity = 1u;
        else if (sum_b > sum_a * 1.25) polarity = 2u;
        else polarity = 3u;
    }
    CoarseGridOut[id.xy] = pack_cell(hits, avg_d, peak_d, sub_c, polarity);
}

// Stage 1: Find isolated compact novelty blobs (up to 128 candidates, ranked in Stage 2).
[numthreads(8, 8, 1)]
void CursorBlobsCS(uint3 id : SV_DispatchThreadID) {
    if (id.x >= kGridSize || id.y >= kGridSize) return;

    uint center_word = CoarseGrid.Load(int3(id.xy, 0));
    uint c_hits, c_pol;
    float c_avg, c_peak;
    float2 c_sub;
    unpack_cell(center_word, c_hits, c_avg, c_peak, c_sub, c_pol);
    float peak_thresh = lerp(0.32, 0.10, saturate(Sensitivity));
    if (c_hits == 0u || c_peak < peak_thresh) return;

    float2 cell_size = TargetRect.zw / float(kGridSize);
    float own_score = float(c_hits) * c_avg + c_peak * 0.5;

    // Polarity-aware local maximum over 5x5 grid neighborhood:
    // A Frame-A peak (pol=1) does NOT suppress a nearby Frame-B peak (pol=2) and vice versa,
    // so 25-85px cursor moves keep BOTH A and B blobs intact for Phase A sprite matching.
    int2 ci = int2(id.xy);
    [loop] for (int dy = -2; dy <= 2; ++dy) {
        [loop] for (int dx = -2; dx <= 2; ++dx) {
            if (dx == 0 && dy == 0) continue;
            int2 n = ci + int2(dx, dy);
            if (n.x < 0 || n.y < 0 || n.x >= int(kGridSize) || n.y >= int(kGridSize)) continue;
            uint nw = CoarseGrid.Load(int3(n, 0));
            uint nh, npol;
            float na, np;
            float2 ns;
            unpack_cell(nw, nh, na, np, ns, npol);
            if (nh == 0u) continue;
            if ((c_pol == 1u && npol == 2u) || (c_pol == 2u && npol == 1u)) continue;
            float nscore = float(nh) * na + np * 0.5;
            if (nscore > own_score || (nscore == own_score && (dy < 0 || (dy == 0 && dx < 0)))) {
                return;
            }
        }
    }

    // Aggregate 3x3 core centroid, total hits, and dominant polarity (same/mixed polarity only).
    float core_score = 0.0;
    float pol_a_score = 0.0;
    float pol_b_score = 0.0;
    uint core_hits = 0u;
    float2 weighted_pos = float2(0.0, 0.0);
    [loop] for (int cy_off = -1; cy_off <= 1; ++cy_off) {
        [loop] for (int cx_off = -1; cx_off <= 1; ++cx_off) {
            int2 n = ci + int2(cx_off, cy_off);
            if (n.x < 0 || n.y < 0 || n.x >= int(kGridSize) || n.y >= int(kGridSize)) continue;
            uint nw = CoarseGrid.Load(int3(n, 0));
            uint nh, npol;
            float na, np;
            float2 ns;
            unpack_cell(nw, nh, na, np, ns, npol);
            if (nh > 0u) {
                if ((c_pol == 1u && npol == 2u) || (c_pol == 2u && npol == 1u)) continue;
                float w = float(nh) * na;
                core_score += w;
                core_hits += nh;
                if (npol == 1u) pol_a_score += w;
                else if (npol == 2u) pol_b_score += w;
                else { pol_a_score += 0.5 * w; pol_b_score += 0.5 * w; }
                float2 pos = TargetRect.xy + (float2(n) + ns) * cell_size;
                weighted_pos += pos * w;
            }
        }
    }
    float core_score_min = lerp(0.28, 0.06, saturate(Sensitivity));
    if (core_hits < 1u || core_score < core_score_min) return;

    // Per-axis perimeter ring isolation check scaled to angular max_half_px
    // (rejects large moving terrain / propeller / airplane patches in external view).
    float2 max_half_px = compute_max_half_px();
    int2 ring_r = clamp(
        int2(ceil((max_half_px * 1.10) / max(cell_size, float2(1.0, 1.0)))) + int2(2, 2),
        int2(4, 4),
        int2(20, 20));
    uint ring_max_active = uint(max(ring_r.x, ring_r.y) + 2);
    uint ring_active = 0u;
    uint ring_total = 0u;
    [loop] for (int rx = -ring_r.x; rx <= ring_r.x; ++rx) {
        int2 top_n = ci + int2(rx, -ring_r.y);
        if (top_n.x >= 0 && top_n.y >= 0 && top_n.x < int(kGridSize) && top_n.y < int(kGridSize)) {
            ++ring_total;
            if ((CoarseGrid.Load(int3(top_n, 0)) & 31u) >= 2u) ++ring_active;
        }
        int2 bot_n = ci + int2(rx, ring_r.y);
        if (bot_n.x >= 0 && bot_n.y >= 0 && bot_n.x < int(kGridSize) && bot_n.y < int(kGridSize)) {
            ++ring_total;
            if ((CoarseGrid.Load(int3(bot_n, 0)) & 31u) >= 2u) ++ring_active;
        }
    }
    [loop] for (int ry = -ring_r.y + 1; ry <= ring_r.y - 1; ++ry) {
        int2 left_n = ci + int2(-ring_r.x, ry);
        if (left_n.x >= 0 && left_n.y >= 0 && left_n.x < int(kGridSize) && left_n.y < int(kGridSize)) {
            ++ring_total;
            if ((CoarseGrid.Load(int3(left_n, 0)) & 31u) >= 2u) ++ring_active;
        }
        int2 right_n = ci + int2(ring_r.x, ry);
        if (right_n.x >= 0 && right_n.y >= 0 && right_n.x < int(kGridSize) && right_n.y < int(kGridSize)) {
            ++ring_total;
            if ((CoarseGrid.Load(int3(right_n, 0)) & 31u) >= 2u) ++ring_active;
        }
    }
    if (ring_total > 0u && ring_active > ring_max_active) return;

    uint blob_pol = 3u;
    if (pol_a_score > pol_b_score * 1.2) blob_pol = 1u;
    else if (pol_b_score > pol_a_score * 1.2) blob_pol = 2u;

    float2 blob_center = weighted_pos / max(core_score, 1.0e-5);
    uint meta = (min(core_hits, 255u)) | ((blob_pol & 3u) << 8u);
    uint slot_idx = 0u;
    BlobsOut.InterlockedAdd(0u, 1u, slot_idx);
    if (slot_idx < kMaxRawBlobs) {
        uint byte_off = 16u + slot_idx * 16u;
        BlobsOut.Store4(byte_off, uint4(asuint(blob_center.x), asuint(blob_center.y), asuint(core_score), meta));
    }
}

#ifdef XRFG_CURSOR_COMPUTE
groupshared float2 gs_raw_pos[kMaxRawBlobs];
groupshared float gs_raw_score[kMaxRawBlobs];
groupshared uint gs_raw_pol[kMaxRawBlobs];
groupshared uint gs_raw_count;

groupshared float2 gs_pos[kMaxMatchBlobs];
groupshared float2 gs_half[kMaxMatchBlobs];
groupshared float gs_score[kMaxMatchBlobs];
groupshared float gs_mass[kMaxMatchBlobs];
groupshared uint gs_pol[kMaxMatchBlobs];
groupshared uint gs_blob_count;

groupshared float gs_best_score[64];
groupshared uint gs_best_i[64];
groupshared uint gs_best_j[64];
groupshared float2 gs_best_cA[64];
groupshared float2 gs_best_cB[64];
groupshared float gs_best_err[64];
groupshared float gs_diag_err[64];
groupshared float gs_diag_iou[64];
groupshared float gs_diag_cos[64];
groupshared uint gs_diag_rej[64];
groupshared uint gs_dip_ok[8];
groupshared float gs_dip_cos[8];
groupshared float2 gs_dip_dir[8];

void evaluate_sprite_pair(
    float2 cA,
    float2 cB,
    float2 half_r,
    float res_scale,
    float2 max_half_px,
    float fg_thresh,
    float max_sprite_err,
    out float avg_sprite_err,
    out float avg_swap_err,
    out float mask_iou,
    out float sprite_cov,
    out float fg_sum,
    out uint fg_count) {
    avg_sprite_err = 1.0;
    avg_swap_err = 0.0;
    mask_iou = 0.0;
    sprite_cov = 0.0;
    fg_sum = 0.0;
    fg_count = 0u;

    float small_scale = compute_small_scale(res_scale);
    float min_span = 8.0 * small_scale;
    float2 lo_span = min(float2(min_span, min_span), max_half_px);
    float2 span = clamp(half_r + float2(4.0, 4.0) * small_scale, lo_span, max_half_px);
    float sprite_err_sum = 0.0;
    float swap_err_sum = 0.0;
    float inter_sprite_err_sum = 0.0;
    float inter_swap_err_sum = 0.0;
    float inter_sum = 0.0;
    float union_sum = 0.0;
    float cov_sum = 0.0;

    [loop] for (int sy = -5; sy <= 5; ++sy) {
        [loop] for (int sx = -5; sx <= 5; ++sx) {
            float2 u = float2(float(sx), float(sy)) * 0.2 * span;
            float4 aA, bA, aB, bB;
            bool okA, okB;
            float mA = sample_disagreement(cA + u, aA, bA, okA);
            float mB = sample_disagreement(cB + u, aB, bB, okB);
            if (!okA || !okB) continue;
            float w = max(mA, mB);
            if (w > fg_thresh) {
                float iw = min(mA, mB);
                float se = perceptual_diff(aA.rgb, bB.rgb);
                float swe = perceptual_diff(bA.rgb, aB.rgb);
                fg_sum += w;
                ++fg_count;
                sprite_err_sum += w * se;
                swap_err_sum += w * swe;
                inter_sprite_err_sum += iw * se;
                inter_swap_err_sum += iw * swe;
                inter_sum += iw;
                union_sum += w;
                if (se < max_sprite_err) cov_sum += w;
            }
        }
    }
    if (fg_sum > 1.0e-4) {
        // Measure sprite color error over overlapping foreground pixels (min(mA, mB)) when
        // overlap is substantial so a 1-2 px coarse centroid offset on thin ring cursors is
        // not double-penalized (mask_iou already gates spatial alignment).
        bool use_inter = inter_sum > fg_sum * 0.15;
        avg_sprite_err = use_inter ? (inter_sprite_err_sum / inter_sum) : (sprite_err_sum / fg_sum);
        avg_swap_err = use_inter ? (inter_swap_err_sum / inter_sum) : (swap_err_sum / fg_sum);
        mask_iou = inter_sum / max(union_sum, 1.0e-4);
        sprite_cov = cov_sum / fg_sum;
    }
}

// Stage 2: Select top-32 strongest blobs (never dropping central cursor to edge noise),
// refine centroids, pair Frame-A -> Frame-B sprites (or slow overlap), and publish CursorTrack.
[numthreads(64, 1, 1)]
void CursorMatchCS(uint3 gtid : SV_GroupThreadID) {
    uint tid = gtid.x;
    if (tid == 0u) {
        gs_raw_count = min(Blobs.Load(0u), kMaxRawBlobs);
    }
    GroupMemoryBarrierWithGroupSync();

    uint raw_count = gs_raw_count;
    if (raw_count == 0u) return;

    // Load up to 128 raw blobs in parallel (2 per thread).
    float2 eye_center = TargetRect.xy + TargetRect.zw * 0.5;
    float eye_dim = max(TargetRect.z, TargetRect.w);
    [unroll] for (uint load_i = 0u; load_i < 2u; ++load_i) {
        uint idx = tid + load_i * 64u;
        if (idx < raw_count) {
            uint4 raw = Blobs.Load4(16u + idx * 16u);
            float2 p = float2(asfloat(raw.x), asfloat(raw.y));
            float sc = asfloat(raw.z);
            // Gently prefer blobs inside central FOV and near previous cursor track.
            float center_d = length((p - eye_center) / max(TargetRect.zw * 0.5, float2(1.0, 1.0)));
            float center_w = lerp(1.30, 0.65, saturate(center_d));
            float temp_w = 1.0 + temporal_bonus(p, eye_dim) * 1.5;
            gs_raw_pos[idx] = p;
            gs_raw_score[idx] = sc * center_w * temp_w;
            gs_raw_pol[idx] = (raw.w >> 8u) & 3u;
        }
    }
    GroupMemoryBarrierWithGroupSync();

    // Thread 0 selects up to 32 highest-scoring blobs in descending score order
    // (preserving both A and B polarities so Phase A and Phase B top-8 always see the strongest).
    if (tid == 0u) {
        uint sel = 0u;
        uint limit = min(raw_count, kMaxMatchBlobs);
        for (uint pick = 0u; pick < limit; ++pick) {
            uint want_pol = (pick & 1u) == 0u ? 1u : 2u;
            int best_idx = -1;
            float best_val = -1.0;
            for (uint ri = 0u; ri < raw_count; ++ri) {
                if (gs_raw_score[ri] <= 0.0) continue;
                bool pol_match = (gs_raw_pol[ri] == want_pol || gs_raw_pol[ri] == 3u);
                float v = gs_raw_score[ri] * (pol_match ? 1.35 : 0.75);
                if (v > best_val) {
                    best_val = v;
                    best_idx = int(ri);
                }
            }
            if (best_idx < 0) break;
            gs_pos[sel] = gs_raw_pos[uint(best_idx)];
            gs_score[sel] = gs_raw_score[uint(best_idx)];
            gs_pol[sel] = gs_raw_pol[uint(best_idx)];
            gs_raw_score[uint(best_idx)] = -1.0;
            ++sel;
        }
        gs_blob_count = sel;
    }
    GroupMemoryBarrierWithGroupSync();

    uint count = gs_blob_count;
    if (count == 0u) return;

    float2 cell_size = TargetRect.zw / float(kGridSize);
    float res_scale = max(eye_dim / 2000.0, 0.5);
    float2 max_half_px = compute_max_half_px();
    float fg_thresh = lerp(0.16, 0.05, saturate(Sensitivity));
    float tol = saturate(Tolerance);
    float max_sprite_err = lerp(0.12, 0.34, tol);
    float min_iou = lerp(0.50, 0.15, tol);

    // Refine each selected blob's exact pixel centroid using its OWN polarity so nearby
    // Frame-A and Frame-B cursor peaks (25-85px apart) never collapse onto each other, and
    // verify an outer perimeter ring at 1.15 * max_half_px to reject large external-view
    // terrain / propeller / airplane patches.
    if (tid < count) {
        float2 p0 = gs_pos[tid];
        uint my_pol = gs_pol[tid];
        float small_scale_ref = compute_small_scale(res_scale);
        float2 r_scan_lo = min(float2(14.0, 14.0) * small_scale_ref, max_half_px);
        float2 r_scan = clamp(cell_size * 1.8, r_scan_lo, max_half_px * 0.75);
        float r_jit_ref = compute_r_jit(local_mv_pitch(p0), res_scale, 1.8, 4.2);
        float ham_pad_ref = 14.0 * small_scale_ref;
        float2 wsum = float2(0.0, 0.0);
        float mass = 0.0;
        float2 pmin = p0;
        float2 pmax = p0;
        bool any = false;
        bool touched_outer = false;
        [loop] for (int sy = -5; sy <= 5; ++sy) {
            [loop] for (int sx = -5; sx <= 5; ++sx) {
                float2 p = p0 + float2(float(sx), float(sy)) * (r_scan / 5.0);
                float nA, nB;
                sample_novelty(p, fg_thresh, r_jit_ref, ham_pad_ref, nA, nB);
                float d = (my_pol == 1u) ? nA : ((my_pol == 2u) ? nB : max(nA, nB));
                if (d > fg_thresh) {
                    wsum += p * d;
                    mass += d;
                    if (abs(sx) == 5 || abs(sy) == 5) touched_outer = true;
                    if (!any) {
                        pmin = p;
                        pmax = p;
                        any = true;
                    } else {
                        pmin = min(pmin, p);
                        pmax = max(pmax, p);
                    }
                }
            }
        }
        float2 refined_c = mass > 1.0e-4 ? (wsum / mass) : p0;

        // Shared Pass-2 refinement (one single sample_novelty call site to keep DXBC compact):
        // - Expand to +-0.85 * max_half_px when Pass 1 hit its outer boundary (large flat-top cursor)
        // - Zoom in tightly when Pass 1 stayed small (15-26 px cursor at 6K) so centroid accuracy
        //   improves from ~8 px to ~2-3 px before Phase A scores pairs.
        bool do_pass2 = false;
        bool replace_bounds = false;
        float2 r_scan2 = r_scan;
        if (any && touched_outer && max(max_half_px.x, max_half_px.y) > max(r_scan.x, r_scan.y) * 1.05) {
            do_pass2 = true;
            r_scan2 = max(r_scan, max_half_px * 0.85);
        } else if (any && !touched_outer) {
            float2 raw_he1 = (pmax - pmin) * 0.5;
            if (max(raw_he1.x, raw_he1.y) < max(r_scan.x, r_scan.y) * 0.65) {
                float2 min_tight = float2(8.0, 8.0) * small_scale_ref;
                do_pass2 = true;
                replace_bounds = true;
                r_scan2 = clamp(max(raw_he1 * 1.45, min_tight), min_tight, r_scan * 0.65);
            }
        }
        if (do_pass2) {
            float2 wsum2 = float2(0.0, 0.0);
            float mass2 = 0.0;
            float2 pmin2 = refined_c;
            float2 pmax2 = refined_c;
            bool any2 = false;
            [loop] for (int sy2 = -4; sy2 <= 4; ++sy2) {
                [loop] for (int sx2 = -4; sx2 <= 4; ++sx2) {
                    float2 p = refined_c + float2(float(sx2), float(sy2)) * (r_scan2 / 4.0);
                    float nA, nB;
                    sample_novelty(p, fg_thresh, r_jit_ref, ham_pad_ref, nA, nB);
                    if (my_pol == 1u && nB > nA * 1.25) continue;
                    if (my_pol == 2u && nA > nB * 1.25) continue;
                    float d = (my_pol == 1u) ? nA : ((my_pol == 2u) ? nB : max(nA, nB));
                    if (d > fg_thresh) {
                        wsum2 += p * d;
                        mass2 += d;
                        if (!any2) {
                            pmin2 = p;
                            pmax2 = p;
                            any2 = true;
                        } else {
                            pmin2 = min(pmin2, p);
                            pmax2 = max(pmax2, p);
                        }
                    }
                }
            }
            if (any2 && mass2 > 1.0e-4) {
                refined_c = wsum2 / mass2;
                mass = max(mass, mass2);
                pmin = replace_bounds ? pmin2 : min(pmin, pmin2);
                pmax = replace_bounds ? pmax2 : max(pmax, pmax2);
            }
        }
        gs_pos[tid] = refined_c;

        // Check 16 perimeter taps at 1.15 * max_half_px around refined_c: a compact cursor
        // has a clean outer boundary, whereas moving ground/airplane patches stay active.
        float2 perim_r = max_half_px * 1.15;
        uint perim_hits = 0u;
        [loop] for (uint pk = 0u; pk < 16u; ++pk) {
            float ang = float(pk) * (6.2831853 / 16.0);
            float2 pp = refined_c + float2(cos(ang), sin(ang)) * perim_r;
            float pnA, pnB;
            sample_novelty(pp, fg_thresh, r_jit_ref, ham_pad_ref, pnA, pnB);
            if (max(pnA, pnB) > fg_thresh) ++perim_hits;
        }

        float2 min_he = min(float2(5.0, 5.0) * res_scale, max_half_px);
        float2 raw_he = any ? (pmax - pmin) * 0.5 : float2(10.0 * res_scale, 10.0 * res_scale);
        float2 ang_he = raw_he / max(max_half_px, float2(1.0, 1.0));
        float ang_floor = (4.0 * res_scale) / max(min(max_half_px.x, max_half_px.y), 1.0);
        float aspect = max(ang_he.x, ang_he.y) / max(min(ang_he.x, ang_he.y), ang_floor);
        // Allow up to 3 stray dial taps on the outer ring (so real cursors over busy cockpit
        // instruments are never dropped); full 1D cockpit edges are rejected in the final bbox check.
        bool size_ok = raw_he.x <= max_half_px.x * 1.05 && raw_he.y <= max_half_px.y * 1.05 &&
            aspect <= 2.4 && perim_hits <= 3u;
        float2 he = max(raw_he, min_he);
        gs_half[tid] = clamp(he, min_he, max_half_px);
        gs_mass[tid] = size_ok ? mass : 0.0;
    }
    GroupMemoryBarrierWithGroupSync();

    // Phase A: Separated moving sprite pair search across polarity-compatible ordered pairs (i=A, j=B).
    float best_s = -1.0;
    uint best_i = 0u;
    uint best_j = 0u;
    float2 best_ca = float2(0.0, 0.0);
    float2 best_cb = float2(0.0, 0.0);
    float diag_err = 1.0;
    float diag_iou = 0.0;
    float diag_cos = 0.0;
    uint diag_rej = count >= 2u ? 3u : 2u;

    bool has_mouse = (Flags & kFlagHasMouseDelta) != 0u && length(MouseDelta) >= 1.0;
    float2 mdir = has_mouse ? normalize(MouseDelta) : float2(1.0, 0.0);
    float min_dir_cos = lerp(0.70, 0.00, tol);

    if (count >= 2u) {
        uint total_pairs = count * (count - 1u);
        for (uint p = tid; p < total_pairs; p += 64u) {
            uint i = p / (count - 1u);
            uint j = p % (count - 1u);
            if (j >= i) ++j;
            if (gs_mass[i] < 0.12 || gs_mass[j] < 0.12) continue;

            // Enforce Frame-A -> Frame-B novelty polarity (reject A->A, B->B, B->A).
            if (gs_pol[i] == 2u || gs_pol[j] == 1u) continue;

            float2 cA = gs_pos[i];
            float2 cB = gs_pos[j];
            float dist = length(cB - cA);
            float min_pair_dist = max(4.0 * compute_small_scale(res_scale), 0.30 * min(cell_size.x, cell_size.y));
            if (dist < min_pair_dist || dist > 0.24 * eye_dim) continue;

            // Head-rotation-invariant mouse direction check:
            // cB - cA is cursor motion relative to the cockpit background (head rotation already
            // removed by mv); cB - a_camB is motion in Frame B's camera space. Never subtract raw
            // Frame-A pixel coordinates (which would re-inject full head rotation).
            float2 disp_cockpit = cB - cA;
            float len_cockpit = length(disp_cockpit);
            float dir_cos = 0.5;
            if (has_mouse) {
                float best_cos = -1.0;
                if (len_cockpit >= 2.0) {
                    best_cos = max(best_cos, dot(disp_cockpit / len_cockpit, mdir));
                }
                MappedCoord a_img = prev_image_for_current(cA);
                if (a_img.valid >= 0.5) {
                    MappedCoord a_camB = map_source_to_target_q(
                        a_img.coordinate, TargetRect, SourceRect, TargetTangents, SourceTangents, TargetToSourceRotation);
                    if (a_camB.valid >= 0.5) {
                        float2 disp_cam = cB - a_camB.coordinate;
                        float len_cam = length(disp_cam);
                        if (len_cam >= 2.0) {
                            best_cos = max(best_cos, dot(disp_cam / len_cam, mdir));
                        }
                    }
                }
                if (best_cos > -1.0) dir_cos = best_cos;
            }

            float avg_err, swap_err, iou, sprite_cov, fg_sum;
            uint fg_cnt;
            float2 he = max(gs_half[i], gs_half[j]);
            evaluate_sprite_pair(cA, cB, he, res_scale, max_half_px, fg_thresh, max_sprite_err,
                avg_err, swap_err, iou, sprite_cov, fg_sum, fg_cnt);

            if (fg_cnt < 4u || fg_sum < 0.25) {
                if (diag_rej < 4u) diag_rej = 4u;
                continue;
            }
            // When crossing a contrast boundary (e.g. dark cockpit frame <-> bright sky/runway),
            // mask_iou drops even though cursor pixels match identically. Keep a real raw-IoU floor
            // (0.13 at 50% tol) so tiny specular noise cannot spoof eff_iou while real cursor
            // boundary crossings stay smooth.
            float min_raw_iou = lerp(0.18, 0.08, tol);
            float eff_iou = (iou >= min_raw_iou && avg_err < max_sprite_err * 0.85 && (!has_mouse || dir_cos >= min_dir_cos))
                ? max(iou, min(sprite_cov, iou + 0.40) * 0.75)
                : iou;
            if (avg_err < diag_err) {
                diag_err = avg_err;
                diag_iou = eff_iou;
                diag_cos = dir_cos;
            }

            // Balanced cold-acquisition gates vs smooth continuation near PrevCursorPos:
            // relies on geometric compactness (perim_hits <= 1 & final bbox check) to reject
            // cockpit edges without starving real cursor sweeps during taxiing / head turns.
            bool near_prev = PrevCursorWeight > 0.0 && prev_cursor_dist(cA) <= 0.16 * eye_dim;
            float req_err = near_prev ? max_sprite_err : lerp(0.14, 0.28, tol);
            float req_iou = near_prev ? min_iou : lerp(0.46, 0.22, tol);
            float req_cos = near_prev ? min_dir_cos : lerp(0.65, 0.20, tol);

            if (!near_prev) {
                float2 uvA = (cA - TargetRect.xy) / max(TargetRect.zw, float2(1.0, 1.0));
                float2 uvB = (cB - TargetRect.xy) / max(TargetRect.zw, float2(1.0, 1.0));
                if (uvA.x < 0.05 || uvA.x > 0.95 || uvA.y < 0.05 || uvA.y > 0.95 ||
                    uvB.x < 0.05 || uvB.x > 0.95 || uvB.y < 0.05 || uvB.y > 0.95) {
                    if (diag_rej < 3u) diag_rej = 3u;
                    continue;
                }
            }

            bool bg_proves_forward = swap_err > avg_err + 0.04;
            if (has_mouse && !bg_proves_forward && dir_cos < max(req_cos, 0.20)) {
                if (diag_rej < 3u) diag_rej = 3u;
                continue;
            }
            if (has_mouse && bg_proves_forward && dir_cos < req_cos) {
                if (diag_rej < 3u) diag_rej = 3u;
                continue;
            }
            // Small anti-aliased cursors crossing light/dark backgrounds can reach err ~= 0.22-0.27
            // even while shape (eff_iou >= 0.45) and direction (dir_cos >= 0.90) are dead-on.
            float eff_req_err = (eff_iou >= 0.45 && dir_cos >= 0.90) ? min(req_err + 0.06, 0.30) : req_err;
            if (avg_err > eff_req_err || eff_iou < req_iou) {
                if (diag_rej < 5u) diag_rej = 5u;
                continue;
            }
            // Over a uniform sky or uniform cockpit floor, uncovered backgrounds at A and B
            // match each other (swap_err ~= 0.01 < avg_err ~= 0.08). Only reject via swap_err
            // when avg_err is genuinely poor (indicating a reversed pair on a textured background).
            if (avg_err > 0.22 && swap_err + 0.08 < avg_err) {
                if (diag_rej < 5u) diag_rej = 5u;
                continue;
            }

            // Cross-eye stereo Y consistency: real VR cursors share Y within ~0-2% across eyes.
            float stereo_adj = 0.0;
            if (StereoHintY >= 0.0) {
                float cand_y = (cB.y - TargetRect.y) / max(TargetRect.w, 1.0);
                float dy_s = abs(cand_y - StereoHintY);
                if (dy_s < 0.08) {
                    stereo_adj = 0.45 * (1.0 - smoothstep(0.03, 0.08, dy_s));
                } else if (!(avg_err < 0.09 && iou > 0.70 && dir_cos > 0.90)) {
                    stereo_adj = -0.65;
                }
            }

            // Bonus for clean polarity (A=1, B=2), temporal continuity, stereo agreement, and moderate distance.
            float pol_bonus = (gs_pol[i] == 1u && gs_pol[j] == 2u) ? 0.35 : 0.0;
            float temp_bonus = temporal_bonus(cA, eye_dim);
            float dist_pen = saturate((dist / eye_dim - 0.14) * 2.2) * 0.45;
            float score = (1.0 - avg_err * 2.5) + eff_iou * 1.2 + dir_cos * 0.55 + pol_bonus +
                temp_bonus + stereo_adj - dist_pen +
                min(fg_sum * 0.04, 0.3) + min(max(swap_err - avg_err, 0.0), 0.20);
            if (score > best_s) {
                best_s = score;
                best_i = i;
                best_j = j;
                best_ca = cA;
                best_cb = cB;
                diag_err = avg_err;
                diag_iou = eff_iou;
                diag_cos = dir_cos;
                diag_rej = 0u;
            }
        }
    }

    gs_best_score[tid] = best_s;
    gs_best_i[tid] = best_i;
    gs_best_j[tid] = best_j;
    gs_best_cA[tid] = best_ca;
    gs_best_cB[tid] = best_cb;
    gs_diag_err[tid] = diag_err;
    gs_diag_iou[tid] = diag_iou;
    gs_diag_cos[tid] = diag_cos;
    gs_diag_rej[tid] = diag_rej;
    GroupMemoryBarrierWithGroupSync();

    [unroll] for (uint stride = 32u; stride > 0u; stride >>= 1u) {
        if (tid < stride) {
            bool better = gs_best_score[tid + stride] > gs_best_score[tid];
            if (!better && gs_best_score[tid] < 0.0 && gs_best_score[tid + stride] < 0.0) {
                if (gs_diag_err[tid + stride] < gs_diag_err[tid]) {
                    gs_diag_err[tid] = gs_diag_err[tid + stride];
                    gs_diag_iou[tid] = gs_diag_iou[tid + stride];
                    gs_diag_cos[tid] = gs_diag_cos[tid + stride];
                }
                gs_diag_rej[tid] = max(gs_diag_rej[tid], gs_diag_rej[tid + stride]);
            }
            if (better) {
                gs_best_score[tid] = gs_best_score[tid + stride];
                gs_best_i[tid] = gs_best_i[tid + stride];
                gs_best_j[tid] = gs_best_j[tid + stride];
                gs_best_cA[tid] = gs_best_cA[tid + stride];
                gs_best_cB[tid] = gs_best_cB[tid + stride];
                gs_diag_err[tid] = gs_diag_err[tid + stride];
                gs_diag_iou[tid] = gs_diag_iou[tid + stride];
                gs_diag_cos[tid] = gs_diag_cos[tid + stride];
                gs_diag_rej[tid] = gs_diag_rej[tid + stride];
            }
        }
        GroupMemoryBarrierWithGroupSync();
    }

    float accept_floor = lerp(1.05, 0.50, tol);
    bool found = gs_best_score[0] > accept_floor;
    uint track_mode = found ? 1u : 0u;

    // Phase B: Slow-move continuation detector (ONLY runs near an existing PrevCursorPos lock;
    // never starts a cold lock on mode=2, eliminating single-eye/noisy-scene hallucinations).
    if (!found && has_mouse && PrevCursorWeight > 0.0) {
        uint cand_n = min(count, 8u);
        float small_scale_b = compute_small_scale(res_scale);
        float dip_detect = lerp(0.18, 0.06, saturate(Sensitivity));
        float ham_pad_b = 14.0 * small_scale_b;
        float min_dip_bal = lerp(0.18, 0.06, tol);
        float min_dip_cos = lerp(0.45, 0.00, tol);

        // Compute novelty dipole (c_novA -> c_novB) for top 8 blobs near PrevCursorPos.
        if (tid < 8u) {
            gs_dip_ok[tid] = 0u;
            gs_dip_cos[tid] = 0.0;
            gs_dip_dir[tid] = mdir;
            if (tid < cand_n && gs_mass[tid] >= 0.10 &&
                prev_cursor_dist(gs_pos[tid]) <= 0.12 * eye_dim) {
                float2 bpos0 = gs_pos[tid];
                float2 bhalf0 = gs_half[tid];
                float r_jit_dip = compute_r_jit(local_mv_pitch(bpos0), res_scale, 1.5, 3.8);
                float2 dspan_hi = max_half_px * 1.25;
                float2 dspan_lo = min(float2(10.0, 10.0) * small_scale_b, dspan_hi);
                float2 dspan = clamp(bhalf0 + float2(8.0, 8.0) * small_scale_b, dspan_lo, dspan_hi);
                float sumA = 0.0;
                float sumB = 0.0;
                float2 wA = float2(0.0, 0.0);
                float2 wB = float2(0.0, 0.0);
                [loop] for (int dsy = -3; dsy <= 3; ++dsy) {
                    [loop] for (int dsx = -3; dsx <= 3; ++dsx) {
                        float2 dp = bpos0 + float2(float(dsx), float(dsy)) * (dspan / 3.0);
                        float nA, nB;
                        sample_novelty(dp, dip_detect, r_jit_dip, ham_pad_b, nA, nB);
                        if (nA > dip_detect) { sumA += nA; wA += dp * nA; }
                        if (nB > dip_detect) { sumB += nB; wB += dp * nB; }
                    }
                }
                if (sumA > 0.08 && sumB > 0.08) {
                    float bal = min(sumA, sumB) / max(sumA, sumB);
                    float2 disp_ab = (wB / sumB) - (wA / sumA);
                    float dlen = length(disp_ab);
                    if (bal >= min_dip_bal && dlen >= 1.5 * small_scale_b) {
                        float2 ddir = disp_ab / dlen;
                        float dcos = dot(ddir, mdir);
                        if (dcos >= min_dip_cos) {
                            gs_dip_ok[tid] = 1u;
                            gs_dip_cos[tid] = dcos;
                            // Blend dipole direction and mouse direction so small-step angle is accurate.
                            gs_dip_dir[tid] = normalize(lerp(mdir, ddir, 0.45));
                        }
                    }
                }
            }
        }
        GroupMemoryBarrierWithGroupSync();

        // 8 candidate blobs x 8 distances = 64 threads in parallel.
        float slow_score = -1.0;
        uint slow_bi = 0u;
        float2 slow_ca = float2(0.0, 0.0);
        float2 slow_cb = float2(0.0, 0.0);
        float slow_max_ratio = lerp(0.38, 0.62, tol);

        uint blob_k = tid / 8u;
        uint dist_k = tid % 8u;
        if (blob_k < cand_n && gs_dip_ok[blob_k] != 0u) {
            static const float kSlowDists[8] = { 3.5, 6.0, 9.5, 14.0, 20.0, 28.0, 38.0, 52.0 };
            float2 bpos = gs_pos[blob_k];
            float2 bhalf = gs_half[blob_k];
            float2 sdir = gs_dip_dir[blob_k];
            float r_jit_dip_s = compute_r_jit(local_mv_pitch(bpos), res_scale, 1.5, 3.8);
            float dist = kSlowDists[dist_k] * small_scale_b;
            float2 shift = sdir * dist;

            float2 span_hi = max_half_px * 1.15;
            float2 span_lo = min(float2(10.0, 10.0) * small_scale_b, span_hi);
            float2 span = clamp(bhalf + float2(8.0, 8.0) * small_scale_b, span_lo, span_hi);
            float unshifted_sum = 0.0;
            float shifted_sum = 0.0;
            uint lead_cnt = 0u;
            uint trail_cnt = 0u;

            [loop] for (int bsy = -4; bsy <= 4; ++bsy) {
                [loop] for (int bsx = -4; bsx <= 4; ++bsx) {
                    float2 p = bpos + float2(float(bsx), float(bsy)) * 0.25 * span;
                    float nA, nB;
                    sample_novelty(p, dip_detect, r_jit_dip_s, ham_pad_b, nA, nB);
                    float d0 = max(nA, nB);
                    if (d0 <= dip_detect) continue;
                    if (nB >= nA) {
                        // Leading edge: pixel is cursor in B, so A(p - shift) should match B(p).
                        float4 colB = sample_current(p);
                        MappedCoord a_back = prev_image_for_current(p - shift);
                        float err_lead = a_back.valid >= 0.5
                            ? perceptual_diff(sample_previous(a_back.coordinate).rgb, colB.rgb) : d0;
                        unshifted_sum += nB;
                        shifted_sum += err_lead;
                        ++lead_cnt;
                    } else {
                        // Trailing edge: pixel was cursor in A, so B(p + shift) should match A(a).
                        MappedCoord a_here = prev_image_for_current(p);
                        float err_trail = a_here.valid >= 0.5
                            ? perceptual_diff(sample_previous(a_here.coordinate).rgb, sample_current(p + shift).rgb) : d0;
                        unshifted_sum += nA;
                        shifted_sum += err_trail;
                        ++trail_cnt;
                    }
                }
            }
            if (lead_cnt >= 1u && trail_cnt >= 1u && (lead_cnt + trail_cnt) >= 3u && unshifted_sum > 0.25) {
                float ratio = shifted_sum / unshifted_sum;
                if (ratio < slow_max_ratio) {
                    slow_score = (1.0 - ratio) + gs_dip_cos[blob_k] * 0.25 + temporal_bonus(bpos, eye_dim);
                    slow_bi = blob_k;
                    slow_ca = bpos - 0.5 * shift;
                    slow_cb = bpos + 0.5 * shift;
                }
            }
        }

        gs_best_score[tid] = slow_score;
        gs_best_i[tid] = slow_bi;
        gs_best_cA[tid] = slow_ca;
        gs_best_cB[tid] = slow_cb;
        GroupMemoryBarrierWithGroupSync();

        [unroll] for (uint b_stride = 32u; b_stride > 0u; b_stride >>= 1u) {
            if (tid < b_stride && gs_best_score[tid + b_stride] > gs_best_score[tid]) {
                gs_best_score[tid] = gs_best_score[tid + b_stride];
                gs_best_i[tid] = gs_best_i[tid + b_stride];
                gs_best_cA[tid] = gs_best_cA[tid + b_stride];
                gs_best_cB[tid] = gs_best_cB[tid + b_stride];
            }
            GroupMemoryBarrierWithGroupSync();
        }
        if (gs_best_score[0] > lerp(0.68, 0.40, tol)) {
            found = true;
            track_mode = 2u;
        }
    }

    if (!found) {
        if (tid == 0u) {
            CursorTrack diag_tr = (CursorTrack)0;
            diag_tr.valid = 0u;
            diag_tr.mode = 0u;
            diag_tr.blob_count = min(raw_count, 63u);
            uint rej = gs_diag_rej[0] == 0u ? 6u : gs_diag_rej[0];
            diag_tr.diag_packed = pack_diag(rej, gs_diag_err[0], gs_diag_iou[0], gs_diag_cos[0]);
            diag_tr.posA_B = gs_pos[0];
            diag_tr.posB = count > 1u ? gs_pos[1] : gs_pos[0];
            diag_tr.half_extent = gs_half[0];
            TracksOut[EyeSlot] = diag_tr;
        }
        return;
    }

    // Phase C: Fine 5x5 local shift refinement (2*res_scale step, then 1 px step).
    float2 ref_cA = gs_best_cA[0];
    float2 ref_cB = gs_best_cB[0];
    float2 ref_half = track_mode == 1u
        ? max(gs_half[gs_best_i[0]], gs_half[gs_best_j[0]])
        : gs_half[gs_best_i[0]];

    if (track_mode == 1u) {
        [loop] for (uint pass_i = 0u; pass_i < 2u; ++pass_i) {
            float step_px = pass_i == 0u ? max(2.0, round(res_scale * 1.5)) : 1.0;
            float err_val = 1.0e6;
            float2 cand_cB = ref_cB;
            if (tid < 25u) {
                int ox = int(tid % 5u) - 2;
                int oy = int(tid / 5u) - 2;
                cand_cB = ref_cB + float2(float(ox), float(oy)) * step_px;
                float avg_err, swap_err, iou, sprite_cov, fg_sum;
                uint fg_cnt;
                evaluate_sprite_pair(ref_cA, cand_cB, ref_half, res_scale, max_half_px, fg_thresh, max_sprite_err,
                    avg_err, swap_err, iou, sprite_cov, fg_sum, fg_cnt);
                if (fg_cnt >= 2u) {
                    err_val = avg_err - max(iou, sprite_cov * 0.75) * 0.15;
                }
            }
            gs_best_err[tid] = err_val;
            gs_best_cB[tid] = cand_cB;
            GroupMemoryBarrierWithGroupSync();
            if (tid == 0u) {
                float best_e = gs_best_err[0];
                float2 best_p = gs_best_cB[0];
                for (uint ck = 1u; ck < 25u; ++ck) {
                    if (gs_best_err[ck] < best_e) {
                        best_e = gs_best_err[ck];
                        best_p = gs_best_cB[ck];
                    }
                }
                gs_best_cB[0] = best_p;
            }
            GroupMemoryBarrierWithGroupSync();
            ref_cB = gs_best_cB[0];
        }
    }

    // Thread 0 measures tight sprite-consistent bounding box out to max_half_px and writes final CursorTrack.
    // Rejects locks whose matched foreground extends all the way to the max_half_px ceiling
    // (1D cockpit window/panel edges rather than a compact isolated cursor).
    // For separated tracks (track_mode == 1u), require BOTH mA and mB > bbox_thresh so a real
    // cursor moving by ~1.0 * max_half_px over a uniform background cannot self-collide with its
    // own Frame-B ghost at u = +D (where mB == 0), while translating 1D cockpit edges stay active
    // in both mA and mB all the way to the outer ring and remain strictly rejected.
    if (tid == 0u) {
        float2 scan = max_half_px;
        float2 max_ext = float2(8.0 * res_scale, 8.0 * res_scale);
        float bbox_thresh = max(fg_thresh * 0.7, 0.04);
        float sprite_box_err = max(max_sprite_err * 1.15, 0.24);
        float2 track_dir = ref_cB - ref_cA;
        [loop] for (int esy = -6; esy <= 6; ++esy) {
            [loop] for (int esx = -6; esx <= 6; ++esx) {
                float2 u = float2(float(esx), float(esy)) * (scan / 6.0);
                float4 aA, bA, aB, bB;
                bool okA, okB;
                float mA = sample_disagreement(ref_cA + u, aA, bA, okA);
                float mB = sample_disagreement(ref_cB + u, aB, bB, okB);
                bool fg_match = false;
                if (mA > bbox_thresh && mB > bbox_thresh) {
                    fg_match = true;
                } else if (track_mode == 2u) {
                    // For slow overlapping moves, only allow trailing-side mA or leading-side mB
                    // so the cursor never self-collides with its own ghost at u = +-D.
                    float proj = dot(u, track_dir);
                    fg_match = (mA > bbox_thresh && proj <= 0.0) || (mB > bbox_thresh && proj >= 0.0);
                }
                if (okA && okB && fg_match &&
                    perceptual_diff(aA.rgb, bB.rgb) < sprite_box_err) {
                    max_ext = max(max_ext, abs(u));
                }
            }
        }
        if (max_ext.x >= max_half_px.x * 0.88 || max_ext.y >= max_half_px.y * 0.88) {
            CursorTrack rej_tr = (CursorTrack)0;
            rej_tr.valid = 0u;
            rej_tr.mode = 0u;
            rej_tr.blob_count = min(raw_count, 63u);
            rej_tr.diag_packed = pack_diag(5u, gs_diag_err[0], gs_diag_iou[0], gs_diag_cos[0]);
            rej_tr.posA_B = ref_cA;
            rej_tr.posB = ref_cB;
            rej_tr.half_extent = max_ext;
            TracksOut[EyeSlot] = rej_tr;
            return;
        }
        float pad_ext = 6.0 * res_scale;
        float2 min_final = min(float2(12.0, 12.0) * res_scale, max_half_px);
        float2 final_half = clamp(max_ext + float2(pad_ext, pad_ext), min_final, max_half_px);

        MappedCoord a_img = prev_image_for_current(ref_cA);
        float2 posA_camB = ref_cA;
        if (a_img.valid >= 0.5) {
            MappedCoord a_camB = map_source_to_target_q(
                a_img.coordinate, TargetRect, SourceRect, TargetTangents, SourceTangents, TargetToSourceRotation);
            if (a_camB.valid >= 0.5) posA_camB = a_camB.coordinate;
        }

        MappedCoord b_img = prev_image_for_current(ref_cB);
        float2 posB_camB = ref_cB;
        if (b_img.valid >= 0.5) {
            MappedCoord b_camB = map_source_to_target_q(
                b_img.coordinate, TargetRect, SourceRect, TargetTangents, SourceTangents, TargetToSourceRotation);
            if (b_camB.valid >= 0.5) posB_camB = b_camB.coordinate;
        }

        CursorTrack tr;
        tr.valid = 1u;
        tr.mode = track_mode;
        tr.blob_count = min(raw_count, 63u);
        tr.diag_packed = pack_diag(0u, gs_diag_err[0], gs_diag_iou[0], gs_diag_cos[0]);
        tr.posA_B = ref_cA;
        tr.posA_camB = posA_camB;
        tr.posB = ref_cB;
        tr.posB_camB = posB_camB;
        tr.half_extent = final_half;
        tr.confidence = saturate(gs_best_score[0]);
        tr._pad0 = 0.0;
        TracksOut[EyeSlot] = tr;
    }
}
#endif

struct CursorApplyVertex {
    float4 position : SV_Position;
    float2 local_uv : TEXCOORD0;
    nointerpolation uint quad_id : TEXCOORD1;
    nointerpolation uint blob_pol : TEXCOORD2;
};

// Stage 3 VS:
// Quads 0..2: erase A ghost, erase B ghost, stamp interpolated cursor.
// When DebugFlags & 1 != 0:
//   Quad 3: top-center status pip (orange: 0-1 blobs, yellow: rejected, green: locked).
//   Quads 4..35: hollow boxes around candidate blobs (cyan = Frame A, yellow = Frame B).
CursorApplyVertex CursorApplyVS(uint vertex_id : SV_VertexID) {
    CursorApplyVertex output;
    output.quad_id = vertex_id / 6u;
    output.local_uv = float2(0.0, 0.0);
    output.blob_pol = 0u;
    output.position = float4(0.0, 0.0, 0.0, 1.0);

    bool debug_on = (DebugFlags & 1u) != 0u;
    CursorTrack tr = Tracks[EyeSlot];

    static const uint kCornerIdx[6] = { 0u, 1u, 2u, 2u, 1u, 3u };
    uint c = kCornerIdx[vertex_id % 6u];
    float2 corner_uv = float2((c & 1u) != 0u ? 1.0 : 0.0, (c & 2u) != 0u ? 1.0 : 0.0);
    output.local_uv = corner_uv;

    float2 bmin = float2(0.0, 0.0);
    float2 bmax = float2(0.0, 0.0);
    bool emit = false;
    bool use_eye_ndc_direct = false;

    if (output.quad_id < 3u) {
        if (tr.valid != 0u) {
            float res_scale = max(max(TargetRect.z, TargetRect.w) / 2000.0, 0.5);
            // Tight cleanup margin (8*res_scale) around posA/posB: covers FidelityFX's local
            // flow distortion without patching a wide box across animated glass cockpit displays.
            float2 flow_pad = tr.half_extent + float2(8.0, 8.0) * res_scale;
            if (output.quad_id == 0u) {
                float2 ghost_a = lerp(tr.posA_camB, tr.posA_B, Fraction);
                bmin = min(tr.posA_camB, ghost_a) - flow_pad;
                bmax = max(tr.posA_camB, ghost_a) + flow_pad;
            } else if (output.quad_id == 1u) {
                float2 ghost_b = lerp(tr.posB_camB, tr.posB, Fraction);
                bmin = min(tr.posB, ghost_b) - flow_pad;
                bmax = max(tr.posB, ghost_b) + flow_pad;
            } else {
                float2 posT = lerp(tr.posA_camB, tr.posB, Fraction);
                bmin = posT - tr.half_extent;
                bmax = posT + tr.half_extent;
            }
            emit = true;
        }
    } else if (debug_on && output.quad_id == 3u) {
        bmin = float2(0.47, 0.28);
        bmax = float2(0.53, 0.295);
        emit = true;
        use_eye_ndc_direct = true;
    } else if (debug_on && tr.valid == 0u && output.quad_id >= 4u && output.quad_id < 12u) {
        // Only show top 8 raw candidate boxes when unlocked (avoids clutter while tracking cleanly).
        uint blob_idx = output.quad_id - 4u;
        uint blob_count = min(Blobs.Load(0u), 8u);
        if (blob_idx < blob_count) {
            uint4 raw = Blobs.Load4(16u + blob_idx * 16u);
            float2 bp = float2(asfloat(raw.x), asfloat(raw.y));
            float r = max(TargetRect.z, TargetRect.w) * 0.012;
            bmin = bp - float2(r, r);
            bmax = bp + float2(r, r);
            output.blob_pol = (raw.w >> 8u) & 3u;
            emit = true;
        }
    }

    if (!emit) return output;

    if (use_eye_ndc_direct) {
        float2 uv = lerp(bmin, bmax, corner_uv);
        output.position = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
        return output;
    }

    bmin = clamp(bmin, TargetRect.xy, TargetRect.xy + TargetRect.zw);
    bmax = clamp(bmax, TargetRect.xy, TargetRect.xy + TargetRect.zw);
    float2 corner_b = lerp(bmin, bmax, corner_uv);
    float2 corner_out = current_to_output(corner_b);

    float2 uv = (corner_out - TargetRect.xy) / max(TargetRect.zw, float2(1.0, 1.0));
    output.position = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0);
    return output;
}

float cursor_mask_at(float2 p) {
    float4 ca, cb;
    bool ok;
    float m = sample_disagreement(p, ca, cb, ok);
    return ok ? m : 0.0;
}

float dilated_cursor_mask_at(float2 p, float step_px) {
    float m = cursor_mask_at(p);
    m = max(m, cursor_mask_at(p + float2(step_px, 0.0)));
    m = max(m, cursor_mask_at(p + float2(-step_px, 0.0)));
    m = max(m, cursor_mask_at(p + float2(0.0, step_px)));
    m = max(m, cursor_mask_at(p + float2(0.0, -step_px)));
    return m;
}

float4 CursorApplyPS(CursorApplyVertex input) : SV_Target {
    bool debug_on = (DebugFlags & 1u) != 0u;
    CursorTrack tr = Tracks[EyeSlot];

    if (input.quad_id == 3u) {
        if (!debug_on) discard;
        if (tr.valid != 0u) {
            return float4(0.05, 1.0, 0.15, 0.85);
        }
        if (tr.blob_count >= 2u) {
            return float4(1.0, 0.85, 0.05, 0.85);
        }
        return float4(1.0, 0.35, 0.0, 0.85);
    }

    if (input.quad_id >= 4u) {
        if (!debug_on) discard;
        float2 d = min(input.local_uv, 1.0 - input.local_uv);
        if (min(d.x, d.y) > 0.14) discard;
        if (input.blob_pol == 1u) return float4(0.0, 0.9, 1.0, 0.80); // Cyan = Frame A candidate
        return float4(1.0, 0.9, 0.0, 0.80); // Yellow = Frame B / mixed candidate
    }

    if (tr.valid == 0u) discard;

    if (debug_on) {
        float2 d_uv = min(input.local_uv, 1.0 - input.local_uv);
        if (min(d_uv.x, d_uv.y) < 0.06) {
            if (input.quad_id == 0u) return float4(1.0, 0.15, 0.15, 0.85);
            if (input.quad_id == 1u) return float4(0.15, 0.45, 1.0, 0.85);
            return float4(0.1, 1.0, 0.2, 0.90);
        }
    }

    float res_scale = max(max(TargetRect.z, TargetRect.w) / 2000.0, 0.5);
    float matte_lo = lerp(0.10, 0.03, saturate(Sensitivity));
    float matte_hi = lerp(0.26, 0.11, saturate(Sensitivity));
    float taper_px = 4.0 * res_scale;
    float flow_inner_pad = 2.0 * res_scale;
    float flow_outer_pad = 8.0 * res_scale;

    float2 p = output_to_current(floor(input.position.xy));

    // Quad 0: Restore clean uncovered Frame-B background across posA + tight flow halo using
    // camera-compensated residual_disp (exact match to Hybrid frame_synthesis.hlsl so head turns
    // and aircraft banking never create a shifted refractive bubble).
    if (input.quad_id == 0u) {
        float2 ghost_a = lerp(tr.posA_camB, tr.posA_B, Fraction);
        bool mv_ok = false;
        float2 mv = game_motion_for_pixel(p, mv_ok);
        float2 residual_disp = float2(0.0, 0.0);
        if (mv_ok) {
            MappedCoord prev_in_B = map_source_to_target_q(
                p + mv, TargetRect, SourceRect, TargetTangents, SourceTangents, TargetToSourceRotation);
            if (prev_in_B.valid >= 0.5) {
                residual_disp = prev_in_B.coordinate - p;
            }
        } else {
            residual_disp = tr.posA_camB - tr.posA_B;
        }
        float2 p_B = p - (1.0 - Fraction) * residual_disp;

        // Safety: never copy pixels from inside Frame B's cursor (posB) into the background.
        float2 d_to_B = abs(p_B - tr.posB) / max(tr.half_extent, float2(1.0, 1.0));
        if (max(d_to_B.x, d_to_B.y) < 1.02) discard;
        if (tr.mode == 2u) {
            float2 mid = 0.5 * (tr.posA_B + tr.posB);
            if (dot(p_B - mid, tr.posB - tr.posA_B) > 0.0) discard;
        }

        float2 d_box = abs(p - ghost_a);
        float2 inner = tr.half_extent + float2(flow_inner_pad, flow_inner_pad);
        float2 outer = tr.half_extent + float2(flow_outer_pad, flow_outer_pad);
        float2 edge = 1.0 - smoothstep(inner, outer, d_box);
        float alpha = min(edge.x, edge.y);
        if (alpha <= 1.0e-3) discard;
        float4 bg = sample_current(p_B);
        return float4(saturate(bg.rgb), alpha);
    }

    // Quad 1: Restore clean uncovered Frame-A background across posB + tight flow halo using
    // exact camera-compensated residual_disp + map_target_to_source_q (matching frame_synthesis.hlsl).
    if (input.quad_id == 1u) {
        float2 ghost_b = lerp(tr.posB_camB, tr.posB, Fraction);
        bool mv_ok = false;
        float2 mv = game_motion_for_pixel(p, mv_ok);
        float2 residual_disp = float2(0.0, 0.0);
        if (mv_ok) {
            MappedCoord prev_in_B = map_source_to_target_q(
                p + mv, TargetRect, SourceRect, TargetTangents, SourceTangents, TargetToSourceRotation);
            if (prev_in_B.valid >= 0.5) {
                residual_disp = prev_in_B.coordinate - p;
            }
        } else {
            residual_disp = tr.posB_camB - tr.posB;
        }
        float2 p_B = p - (1.0 - Fraction) * residual_disp;

        // Safety: never copy pixels from inside Frame A's cursor (posA_B) into the background.
        float2 d_to_A = abs(p_B - tr.posA_B) / max(tr.half_extent, float2(1.0, 1.0));
        if (max(d_to_A.x, d_to_A.y) < 1.02) discard;
        if (tr.mode == 2u) {
            float2 mid = 0.5 * (tr.posA_B + tr.posB);
            if (dot(p_B - mid, tr.posB - tr.posA_B) < 0.0) discard;
        }

        float2 d_box = abs(p - ghost_b);
        float2 inner = tr.half_extent + float2(flow_inner_pad, flow_inner_pad);
        float2 outer = tr.half_extent + float2(flow_outer_pad, flow_outer_pad);
        float2 edge = 1.0 - smoothstep(inner, outer, d_box);
        float alpha = min(edge.x, edge.y);
        if (alpha <= 1.0e-3) discard;

        MappedCoord a_bg = map_target_to_source_q(
            p + Fraction * residual_disp, TargetRect, SourceRect, TargetTangents, SourceTangents, TargetToSourceRotation);
        if (a_bg.valid < 0.5) discard;
        float4 bg = sample_previous(a_bg.coordinate);
        return float4(saturate(bg.rgb), alpha);
    }

    // Quad 2: Stamp the interpolated cursor at posT using jitter-immune novelty gated by
    // sprite color consistency (fgA ~= fgB) so cockpit dial/text shimmer inside the cursor
    // box is never copied onto the moving cursor.
    float2 posT = lerp(tr.posA_camB, tr.posB, Fraction);
    float2 u = p - posT;
    float2 edge = 1.0 - smoothstep(tr.half_extent - float2(taper_px, taper_px), tr.half_extent, abs(u));
    float box_fade = min(edge.x, edge.y);
    if (box_fade <= 1.0e-3) discard;

    float2 qA = tr.posA_B + u;
    float2 qB = tr.posB + u;
    float4 fgA, bgA, bgB, fgB;
    bool okA, okB;
    float mA = sample_disagreement(qA, fgA, bgA, okA);
    float mB = sample_disagreement(qB, bgB, fgB, okB);
    if (!okA || !okB) discard;

    float r_jit_st = compute_r_jit(local_mv_pitch(qB), res_scale, 1.5, 3.8);
    float ham_pad_st = 10.0 * compute_small_scale(res_scale);
    float nA_at_A, nB_at_A, nA_at_B, nB_at_B;
    sample_novelty(qA, matte_lo * 0.6, r_jit_st, ham_pad_st, nA_at_A, nB_at_A);
    sample_novelty(qB, matte_lo * 0.6, r_jit_st, ham_pad_st, nA_at_B, nB_at_B);

    float m_nov = max(nA_at_A, nB_at_B);
    float sprite_diff = perceptual_diff(fgA.rgb, fgB.rgb);
    float sprite_match = 1.0 - smoothstep(0.10, 0.28, sprite_diff);
    float alpha = smoothstep(matte_lo, matte_hi * 1.15, m_nov) * sprite_match * box_fade;
    if (alpha <= 1.0e-3) discard;

    float3 sprite_rgb;
    if (nB_at_B > nA_at_A * 1.6) {
        sprite_rgb = fgB.rgb;
    } else if (nA_at_A > nB_at_B * 1.6) {
        sprite_rgb = fgA.rgb;
    } else {
        sprite_rgb = lerp(fgA.rgb, fgB.rgb, Fraction);
    }

    return float4(saturate(sprite_rgb), alpha);
}
