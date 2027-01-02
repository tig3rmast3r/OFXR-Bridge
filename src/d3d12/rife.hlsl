cbuffer Params : register(b0) {
    float4 rotation;
    float4 sourceFov;
    float4 targetFov;
    float4 sourceRect;
    uint workWidth, workHeight, sourceSlice, planeOffset;
    uint textureWidth, textureHeight, proxy, sourceSliceA;
    float4 rotationA;
    float4 sourceFovA;
    float4 mvOutputRect;
    float4 mvSampleRect;
    float2 mvScale;
    float2 mvJitterDelta;
    uint splatWidth, splatHeight, splatEye, splatMvOrigin;
    float4 refRotation;
    uint hudFlags, stillDims;
};
Texture2DArray<float4> source : register(t0);
Texture2DArray<float4> peerSource : register(t1);
Buffer<float> result : register(t2);
Texture2DArray<float2> gameMotion : register(t3);
Texture2DArray<uint> mvSplatSrv : register(t4);
Texture2DArray<uint> stillMaskSrv : register(t5);
RWBuffer<float> packed : register(u0);
RWTexture2DArray<uint> mvSplatUav : register(u3);
RWTexture2DArray<uint> stillMaskMip0Uav : register(u4);
RWTexture2DArray<uint> stillMaskMip3Uav : register(u5);
RWTexture2DArray<uint> stillMaskMip4Uav : register(u6);
SamplerState linearClamp : register(s0);
uint proxyMode() { return proxy & 3u; }
bool antiShimmerEnabled() { return (proxy & 4u) != 0u; }
bool guidedMvEnabled() { return (proxy & 8u) != 0u; }
bool retimeFlowEnabled() { return (proxy & 16u) != 0u; }
bool hudFixEnabled() { return (hudFlags & 1u) != 0u; }
uint hudStrengthPct() { return min((hudFlags >> 1u) & 127u, 100u); }
uint hudMarginMode() { return (hudFlags >> 8u) & 3u; }
uint hudAgeParity() { return (hudFlags >> 10u) & 1u; }
bool hudHasGameMv() { return (hudFlags & (1u << 11u)) != 0u; }
uint hudEyeIndex() { return (hudFlags >> 12u) & 3u; }
uint2 stillMaskSize() { return uint2(stillDims & 0xFFFFu, stillDims >> 16u); }
float outputFraction() {
    uint f16 = proxy >> 16;
    return f16 == 0u ? 0.5 : float(f16) / 65535.0;
}
float max3(float3 v) { return max(v.x, max(v.y, v.z)); }
float4 median5(float4 a, float4 b, float4 c, float4 d, float4 e) {
    float4 t = min(a, b); b = max(a, b); a = t;
    t = min(c, d); d = max(c, d); c = t;
    a = max(a, c);
    b = min(b, d);
    return max(min(a, b), min(max(a, b), e));
}
float3 encode(float3 c) {
    uint mode = proxyMode();
    float3 v=saturate(c);
    if (mode==1) v=.5 + .5*c/(1+abs(c));
    else if (mode==2) v=lerp(1.055*pow(max(c,1e-8),1.0/2.4)-.055,12.92*c,c<=.0031308);
    return v;
}
float3 decode(float3 c) {
    uint mode = proxyMode();
    float3 v=c;
    if (mode==1) { float3 x=clamp(2*c-1,-.999,.999); v=x/(1-abs(x)); }
    else if (mode==2) v=lerp(pow(max((c+.055)/1.055,1e-8),2.4),c/12.92,c<=.04045);
    return v;
}
float2 clampSourcePixel(float2 v, bool insetBorder) {
    float margin = (insetBorder && sourceRect.z >= 4.0 && sourceRect.w >= 4.0) ? 1.5 : 0.5;
    float2 pixel = sourceRect.xy + clamp(v, 0.0, 1.0) * sourceRect.zw;
    pixel = clamp(pixel, sourceRect.xy + margin, sourceRect.xy + sourceRect.zw - margin);
    return pixel / float2(textureWidth, textureHeight);
}
float2 sourceUV(float2 uv, float4 rot, float4 fov, out float valid) {
    float3 ray = float3(lerp(targetFov.x, targetFov.y, uv.x), lerp(targetFov.z, targetFov.w, uv.y), -1.0);
    ray += 2.0 * cross(rot.xyz, cross(rot.xyz, ray) + rot.w * ray);
    bool inFront = (-ray.z) > 1e-6;
    float2 p = ray.xy / max(-ray.z, 1e-6);
    float2 v = (p - float2(fov.x, fov.z)) / float2(fov.y - fov.x, fov.w - fov.z);
    float edgeDist = min(min(v.x, 1.0 - v.x), min(v.y, 1.0 - v.y));
    float2 texel = 1.0 / max(sourceRect.zw, float2(1.0, 1.0));
    float borderInset = max(texel.x, texel.y) * 1.5;
    float feather = max(0.005, max(texel.x, texel.y) * 4.0);
    valid = inFront ? smoothstep(borderInset, borderInset + feather, edgeDist) : 0.0;
    return clampSourcePixel(v, !inFront || edgeDist < borderInset);
}
float2 targetUvToSourcePixel(float2 uv, float4 rot, float4 fov, out bool valid) {
    float3 ray = float3(lerp(targetFov.x, targetFov.y, uv.x), lerp(targetFov.z, targetFov.w, uv.y), -1.0);
    ray += 2.0 * cross(rot.xyz, cross(rot.xyz, ray) + rot.w * ray);
    bool inFront = (-ray.z) > 1e-6;
    float2 p = ray.xy / max(-ray.z, 1e-6);
    float2 v = (p - float2(fov.x, fov.z)) / float2(fov.y - fov.x, fov.w - fov.z);
    valid = inFront && v.x >= 0.0 && v.x <= 1.0 && v.y >= 0.0 && v.y <= 1.0;
    return sourceRect.xy + v * sourceRect.zw;
}
float2 sourcePixelToTargetUv(float2 srcPx, float4 rot, float4 fov, out bool valid) {
    float2 v = (srcPx - sourceRect.xy) / max(sourceRect.zw, float2(1.0, 1.0));
    float3 srcRay = float3(lerp(fov.x, fov.y, v.x), lerp(fov.z, fov.w, v.y), -1.0);
    float4 invRot = float4(-rot.xyz, rot.w);
    float3 tgtRay = srcRay + 2.0 * cross(invRot.xyz, cross(invRot.xyz, srcRay) + invRot.w * srcRay);
    valid = (-tgtRay.z) > 1e-6;
    float2 p = tgtRay.xy / max(-tgtRay.z, 1e-6);
    return (p - float2(targetFov.x, targetFov.z)) / float2(targetFov.y - targetFov.x, targetFov.w - targetFov.z);
}
float2 sampleGameMotionPx(float2 srcPx, out int2 mvTexel, out bool valid) {
    float2 mvUv = (srcPx - mvOutputRect.xy) / max(mvOutputRect.zw, float2(1.0, 1.0));
    bool inOutput = mvUv.x >= 0.0 && mvUv.x <= 1.0 && mvUv.y >= 0.0 && mvUv.y <= 1.0;
    float2 mvMin = mvSampleRect.xy;
    float2 mvMax = mvSampleRect.xy + mvSampleRect.zw - 1.0;
    float2 coord = clamp(mvSampleRect.xy + mvUv * mvSampleRect.zw - 0.5, mvMin, mvMax);
    mvTexel = int2(round(coord));
    float2 raw = gameMotion.Load(int4(mvTexel, 0, 0));
    valid = inOutput && all(isfinite(raw));
    float2 res = valid ? (raw * mvScale + mvJitterDelta) : float2(0.0, 0.0);
    float mag = length(res);
    if (mag > 2048.0) res *= (2048.0 / mag);
    return res;
}
bool pixelInsideSourceRect(float2 px) {
    float2 lo = sourceRect.xy + 1.5;
    float2 hi = sourceRect.xy + sourceRect.zw - 1.5;
    return px.x >= lo.x && px.y >= lo.y && px.x <= hi.x && px.y <= hi.y;
}
float3 samplePackEncoded(Texture2DArray<float4> tex, float2 uv, float4 rot, float4 fov, uint slice, bool prefilter, bool use3x3, out float valid) {
    float2 uvCenter = sourceUV(uv, rot, fov, valid);
    float3 outRgb = float3(0.0, 0.0, 0.0);
    if (!prefilter) {
        outRgb = encode(tex.SampleLevel(linearClamp, float3(uvCenter, slice), 0).rgb);
    } else {
        float2 cell = 1.0 / max(float2(workWidth, workHeight), float2(1.0, 1.0));
        bool hdr = proxyMode() == 1u;
        float3 accum = float3(0.0, 0.0, 0.0);
        float wSum = 0.0;
        if (use3x3) {
            [unroll] for (int dy = -1; dy <= 1; ++dy) {
                [unroll] for (int dx = -1; dx <= 1; ++dx) {
                    float tapValid = 1.0;
                    float2 tapUv = sourceUV(uv + float2(dx, dy) * (cell * (1.0 / 3.0)), rot, fov, tapValid);
                    float3 s = tex.SampleLevel(linearClamp, float3(tapUv, slice), 0).rgb;
                    float w = (valid >= 1.0) ? 1.0 : max(tapValid, 1e-3);
                    accum += (hdr ? encode(s) : s) * w;
                    wSum += w;
                }
            }
        } else {
            [unroll] for (int dy = 0; dy < 2; ++dy) {
                [unroll] for (int dx = 0; dx < 2; ++dx) {
                    float2 off = float2(dx ? 0.25 : -0.25, dy ? 0.25 : -0.25) * cell;
                    float tapValid = 1.0;
                    float2 tapUv = sourceUV(uv + off, rot, fov, tapValid);
                    float3 s = tex.SampleLevel(linearClamp, float3(tapUv, slice), 0).rgb;
                    float w = (valid >= 1.0) ? 1.0 : max(tapValid, 1e-3);
                    accum += (hdr ? encode(s) : s) * w;
                    wSum += w;
                }
            }
        }
        float3 avg = accum / max(wSum, 1e-4);
        outRgb = hdr ? avg : encode(avg);
    }
    return outRgb;
}
[numthreads(8,8,1)] void pack(uint3 tid:SV_DispatchThreadID) {
    if(tid.x>=workWidth || tid.y>=workHeight) return;
    float2 uv=(float2(tid.xy)+.5)/float2(workWidth,workHeight);
    float2 ratio = sourceRect.zw / max(float2(workWidth, workHeight), float2(1.0, 1.0));
    float maxRatio = max(ratio.x, ratio.y);
    bool prefilter = antiShimmerEnabled() && maxRatio > 1.5;
    bool use3x3 = maxRatio > 4.2;
    float validOwn = 1.0;
    float3 rgb = samplePackEncoded(source, uv, rotation, sourceFov, sourceSlice, prefilter, use3x3, validOwn);
    if (validOwn < 1.0) {
        float validPeer = 0.0;
        float3 peerRgb = samplePackEncoded(peerSource, uv, rotationA, sourceFovA, sourceSliceA, prefilter, use3x3, validPeer);
        if (validPeer > validOwn) {
            float fillWeight = saturate((validPeer - validOwn) / max(validPeer, 1e-4));
            rgb = lerp(rgb, peerRgb, fillWeight);
        }
    }
    uint base=planeOffset+tid.y*workWidth+tid.x, plane=workWidth*workHeight;
    packed[base]=rgb.r; packed[base+plane]=rgb.g; packed[base+2*plane]=rgb.b;
}
[numthreads(8,8,1)] void clearSplat(uint3 tid:SV_DispatchThreadID) {
    if (tid.x >= splatWidth || tid.y >= splatHeight) return;
    mvSplatUav[uint3(tid.xy, splatEye)] = 0u;
}
[numthreads(8,8,1)] void splatMv(uint3 tid:SV_DispatchThreadID) {
    if (splatWidth == 0u || splatHeight == 0u) return;
    int2 boxMin = int2(splatMvOrigin & 0xFFFFu, splatMvOrigin >> 16u);
    int2 mvLo = int2(mvSampleRect.xy);
    int2 mvHi = int2(mvSampleRect.xy + mvSampleRect.zw - 1.0);
    int2 baseT = boxMin + int2(tid.xy) * 2;
    if (baseT.x > mvHi.x || baseT.y > mvHi.y) return;
    float2 invSample = 1.0 / max(mvSampleRect.zw, float2(1.0, 1.0));
    float bestLenPx = 0.0;
    int2 bestTex = mvLo;
    float2 bestBTgt = float2(0.0, 0.0);
    float2 bestDTgt = float2(0.0, 0.0);
    [unroll] for (int dy = 0; dy < 2; ++dy) {
        [unroll] for (int dx = 0; dx < 2; ++dx) {
            int2 t = baseT + int2(dx, dy);
            if (t.x >= mvLo.x && t.y >= mvLo.y && t.x <= mvHi.x && t.y <= mvHi.y) {
                float2 raw = gameMotion.Load(int4(t, 0, 0));
                if (all(isfinite(raw))) {
                    float2 mvPx = raw * mvScale + mvJitterDelta;
                    float mag = length(mvPx);
                    if (mag > 2048.0) mvPx *= (2048.0 / mag);
                    float2 bPx = mvOutputRect.xy + ((float2(t) + 0.5 - mvSampleRect.xy) * invSample) * mvOutputRect.zw;
                    if (pixelInsideSourceRect(bPx)) {
                        bool bOk = false, aOk = false;
                        float2 bTgt = sourcePixelToTargetUv(bPx, rotation, sourceFov, bOk);
                        float2 aTgt = sourcePixelToTargetUv(bPx + mvPx, rotationA, sourceFovA, aOk);
                        if (bOk && aOk) {
                            float2 dTgt = aTgt - bTgt;
                            float lenPx = length(dTgt * sourceRect.zw);
                            if (lenPx > bestLenPx) {
                                bestLenPx = lenPx;
                                bestTex = t;
                                bestBTgt = bTgt;
                                bestDTgt = dTgt;
                            }
                        }
                    }
                }
            }
        }
    }
    if (bestLenPx > 1.5) {
        float fracT = outputFraction();
        float2 midTgt = bestBTgt + (1.0 - fracT) * bestDTgt;
        if (midTgt.x >= 0.0 && midTgt.x <= 1.0 && midTgt.y >= 0.0 && midTgt.y <= 1.0) {
            int2 cell = clamp(int2(floor(midTgt * float2(splatWidth, splatHeight))),
                int2(0, 0), int2(int(splatWidth) - 1, int(splatHeight) - 1));
            uint prio = clamp(uint(round(bestLenPx)), 1u, 255u);
            uint shift = (mvSampleRect.z > 4095.5 || mvSampleRect.w > 4095.5) ? 1u : 0u;
            uint2 loc = uint2(max(bestTex - mvLo, int2(0, 0))) >> shift;
            uint payload = (prio << 24u) | ((loc.y & 0xFFFu) << 12u) | (loc.x & 0xFFFu);
            InterlockedMax(mvSplatUav[uint3(cell, splatEye)], payload);
        }
    }
}
struct Vertex {float4 position:SV_Position;float2 uv:TEXCOORD;};
Vertex vertex(uint id:SV_VertexID) {Vertex v;v.uv=float2((id<<1)&2,id&2);v.position=float4(v.uv*float2(2,-2)+float2(-1,1),0,1);return v;}
float4 loadFlow(int2 p) {
    p=clamp(p,int2(0,0),int2(workWidth-1,workHeight-1));
    uint base=planeOffset+p.y*workWidth+p.x,plane=workWidth*workHeight;
    return float4(result[base],result[base+plane],result[base+2*plane],result[base+3*plane]);
}
float loadMask(int2 p) {
    p=clamp(p,int2(0,0),int2(workWidth-1,workHeight-1));
    return result[planeOffset+4*workWidth*workHeight+p.y*workWidth+p.x];
}
float4 sampleFlowBilinear(float2 p) {
    float2 f = frac(p);
    int2 q = int2(floor(p));
    return lerp(lerp(loadFlow(q), loadFlow(q + int2(1, 0)), f.x),
                lerp(loadFlow(q + int2(0, 1)), loadFlow(q + int2(1, 1)), f.x), f.y);
}
float sampleMaskBilinear(float2 p) {
    float2 f = frac(p);
    int2 q = int2(floor(p));
    return saturate(lerp(lerp(loadMask(q), loadMask(q + int2(1, 0)), f.x),
                         lerp(loadMask(q + int2(0, 1)), loadMask(q + int2(1, 1)), f.x), f.y));
}
float2 targetUvToRefUv(float2 uv) {
    float3 ray = float3(lerp(targetFov.x, targetFov.y, uv.x), lerp(targetFov.z, targetFov.w, uv.y), -1.0);
    ray += 2.0 * cross(refRotation.xyz, cross(refRotation.xyz, ray) + refRotation.w * ray);
    float2 p = ray.xy / max(-ray.z, 1e-6);
    return (p - float2(targetFov.x, targetFov.z)) / float2(targetFov.y - targetFov.x, targetFov.w - targetFov.z);
}

// ---- RIFE StillMask HUD Fix (4 slices/eye: 0=raw, 1=grown, 2/3=age ping-pong) ----
static const uint kRifeStillSlices = 4u;
static const uint kStillValidBit = 128u;
static const uint kStillCockpitBit = 64u;
static const uint kStillCoreBit = 32u;
static const uint kStillInnerBit = 16u;
static const uint kStillBrightBit = 8u;
static const uint kStillStepBit = 4u;
static const uint kStillAgeAliveBit = 1u;
static const uint kStillHelmet = 128u;
static const uint kStillCockpit = 192u;
static const float kStillSharp = 0.5;

uint stillMaskTier(uint word) { return word & 192u; }
uint stillMaskPackFlags(bool cockpit, bool bright, bool isStep) {
    return kStillValidBit | kStillCoreBit | kStillInnerBit |
        (cockpit ? kStillCockpitBit : 0u) |
        (bright ? kStillBrightBit : 0u) |
        (isStep ? kStillStepBit : 0u);
}
int2 stillMaskTexel(float2 px, int2 stillMax) {
    return clamp(int2(floor(px * 0.5)), int2(0, 0), stillMax);
}
uint stillMaskCoarseSrv(int2 coarseTexel, uint sliceBase, uint subslice) {
    return stillMaskSrv.Load(int4(coarseTexel, int(sliceBase + subslice), 4));
}
uint stillMaskWordSrv(int2 texel, uint sliceBase, bool grown) {
    return stillMaskSrv.Load(int4(texel, int(sliceBase + (grown ? 1u : 0u)), 0));
}
bool stillMaskAtTexelSrv(int2 texel, uint sliceBase, uint tier) {
    uint word = stillMaskWordSrv(texel, sliceBase, true);
    return tier == 0u ? (word & kStillValidBit) != 0u : stillMaskTier(word) == tier;
}
bool stillMaskStepAtTexelSrv(int2 texel, uint sliceBase, uint tier) {
    uint word = stillMaskWordSrv(texel, sliceBase, true);
    bool tierOk = tier == 0u ? (word & kStillValidBit) != 0u : stillMaskTier(word) == tier;
    return tierOk && (word & kStillStepBit) != 0u;
}
bool stillMaskExcludedCoarse(
    float2 fromPx, float2 toPx, uint tier, uint globalBits,
    int2 c0, uint c0Coarse, uint sliceBase, int2 stillMax) {
    uint tierBit = tier == 0u ? 3u : (tier == kStillHelmet ? 1u : 2u);
    int2 toTexel = stillMaskTexel(toPx, stillMax);
    int2 c1 = toTexel >> 4;
    int maxD = max(abs(c1.x - c0.x), abs(c1.y - c0.y));
    bool nearAny = maxD == 0 ? (((c0Coarse >> 4u) & tierBit) != 0u)
                 : maxD == 1 ? (((c0Coarse >> 6u) & tierBit) != 0u)
                 : maxD == 2 ? ((c0Coarse & tierBit) != 0u)
                 : true;
    bool excluded = false;
    [branch] if (nearAny) {
        uint c1Exact = maxD == 0 ? ((c0Coarse >> 4u) & 3u) : stillMaskCoarseSrv(c1, sliceBase, 0u);
        [branch] if ((c1Exact & tierBit) != 0u) {
            excluded = stillMaskAtTexelSrv(toTexel, sliceBase, tier);
        }
        uint stepBit = tierBit << 2u;
        [branch] if (!excluded && (globalBits & stepBit) != 0u &&
                     (maxD > 2 || ((c0Coarse & stepBit) != 0u &&
                                   (maxD > 0 || ((c0Coarse >> 4u) & tierBit) != 0u)))) {
            uint taps = clamp(uint(ceil(length(toPx - fromPx) / 4.0)), 1u, 24u);
            [loop] for (uint tap = 1u; tap < taps; ++tap) {
                if (stillMaskStepAtTexelSrv(
                        stillMaskTexel(lerp(fromPx, toPx, float(tap) / float(taps)), stillMax),
                        sliceBase, tier)) {
                    excluded = true;
                    break;
                }
            }
        }
    }
    return excluded;
}

float3 edgeChannels(float4 color) {
    float3 rgb = max(color.rgb, 0.0);
    float y = max(dot(rgb, float3(0.2126, 0.7152, 0.0722)), 0.6 * max(rgb.r, max(rgb.g, rgb.b)));
    float cg = 0.85 * (rgb.g - 0.5 * (rgb.r + rgb.b));
    float co = 0.85 * (0.5 * (rgb.r - rgb.b));
    return float3(y, cg, co);
}
float selectEdgeChannel(float3 ch, uint channel) {
    return channel == 1u ? ch.y : (channel == 2u ? ch.z : ch.x);
}
float hudRgbError(float4 a, float4 b) {
    return max3(abs(encode(a.rgb) - encode(b.rgb)));
}
struct RifeStillTuning {
    uint strengthPct;
    uint margin;
    float edgeThresh;
    float dimCeiling;
    float movedRatio;
    float matchRatio;
    float strokeBtMin;
    float strokeBtRatio;
    float strokeBtMargin;
    float strokeErrRatio;
    float cockpitRatio;
    float subcellPeak;
    float subcellStr;
    uint agePairs;
    uint ageBoost;
};
RifeStillTuning loadRifeStillTuning() {
    RifeStillTuning t;
    t.strengthPct = hudStrengthPct();
    t.margin = hudMarginMode();
    float s = float(t.strengthPct) * 0.01;
    float lo = saturate(s * 2.0);
    float hi = saturate((s - 0.5) * 2.0);
    bool high = s > 0.5;
    t.edgeThresh     = high ? lerp(10.0 / 255.0,  4.5 / 255.0, hi) : lerp(14.0 / 255.0, 10.0 / 255.0, lo);
    t.dimCeiling     = high ? lerp(24.0 / 255.0, 52.0 / 255.0, hi) : lerp(18.0 / 255.0, 24.0 / 255.0, lo);
    t.movedRatio     = high ? lerp(0.05,          0.30,        hi) : lerp(0.03,          0.05,         lo);
    t.matchRatio     = high ? lerp(0.40,          0.25,        hi) : lerp(0.50,          0.40,         lo);
    t.strokeBtMin    = high ? lerp(0.04,          0.015,       hi) : lerp(0.06,          0.04,         lo);
    t.strokeBtRatio  = high ? lerp(0.25,          0.45,        hi) : lerp(0.20,          0.25,         lo);
    t.strokeBtMargin = high ? lerp(0.012,         0.005,       hi) : lerp(0.015,         0.012,        lo);
    t.strokeErrRatio = high ? lerp(0.65,          0.85,        hi) : lerp(0.50,          0.65,         lo);
    t.cockpitRatio   = high ? lerp(1.00,          1.25,        hi) : 1.00;
    t.subcellPeak    = high ? lerp(0.20,          0.05,        hi) : lerp(0.25,          0.20,         lo);
    t.subcellStr     = high ? lerp(0.08,          0.03,        hi) : lerp(0.10,          0.08,         lo);
    t.agePairs       = t.strengthPct >= 80u ? 1u : 2u;
    t.ageBoost       = t.strengthPct >= 75u ? 6u : 4u;
    return t;
}
struct RifeStrokeProbe {
    float2 gradient;
    float strength;
    float2 axis;
    bool edge;
    bool stroke;
    float sharpness;
    uint channel;
};
struct RifeStillMatch {
    bool matched;
    bool stroke;
    bool dim;
    float dimStrength;
};
bool stillPxInsideRect(float2 px) {
    return px.x >= sourceRect.x && px.y >= sourceRect.y &&
           px.x <= sourceRect.x + sourceRect.z - 0.5 &&
           px.y <= sourceRect.y + sourceRect.w - 0.5;
}
float2 mapStillBToA(float2 bPx, out bool valid) {
    float2 v = (bPx - sourceRect.xy) / max(sourceRect.zw, float2(1.0, 1.0));
    float3 ray = float3(lerp(sourceFov.x, sourceFov.y, v.x), lerp(sourceFov.z, sourceFov.w, v.y), -1.0);
    ray += 2.0 * cross(rotation.xyz, cross(rotation.xyz, ray) + rotation.w * ray);
    bool inFront = (-ray.z) > 1e-6;
    float2 p = ray.xy / max(-ray.z, 1e-6);
    float2 va = (p - float2(sourceFovA.x, sourceFovA.z)) / float2(sourceFovA.y - sourceFovA.x, sourceFovA.w - sourceFovA.z);
    valid = inFront && va.x >= 0.0 && va.x <= 1.0 && va.y >= 0.0 && va.y <= 1.0;
    return sourceRect.xy + va * sourceRect.zw;
}
float2 mapStillAToB(float2 aPx, out bool valid) {
    float2 va = (aPx - sourceRect.xy) / max(sourceRect.zw, float2(1.0, 1.0));
    float3 ray = float3(lerp(sourceFovA.x, sourceFovA.y, va.x), lerp(sourceFovA.z, sourceFovA.w, va.y), -1.0);
    float4 invRot = float4(-rotation.xyz, rotation.w);
    ray += 2.0 * cross(invRot.xyz, cross(invRot.xyz, ray) + invRot.w * ray);
    bool inFront = (-ray.z) > 1e-6;
    float2 p = ray.xy / max(-ray.z, 1e-6);
    float2 vb = (p - float2(sourceFov.x, sourceFov.z)) / float2(sourceFov.y - sourceFov.x, sourceFov.w - sourceFov.z);
    valid = inFront && vb.x >= 0.0 && vb.x <= 1.0 && vb.y >= 0.0 && vb.y <= 1.0;
    return sourceRect.xy + vb * sourceRect.zw;
}
float4 sampleFrameAPx(float2 px, out bool valid) {
    valid = stillPxInsideRect(px);
    float2 uv = clamp(px, sourceRect.xy + 0.5, sourceRect.xy + sourceRect.zw - 0.5) / float2(textureWidth, textureHeight);
    return source.SampleLevel(linearClamp, float3(uv, sourceSliceA), 0);
}
float4 sampleFrameBPx(float2 px, out bool valid) {
    valid = stillPxInsideRect(px);
    float2 uv = clamp(px, sourceRect.xy + 0.5, sourceRect.xy + sourceRect.zw - 0.5) / float2(textureWidth, textureHeight);
    return peerSource.SampleLevel(linearClamp, float3(uv, sourceSlice), 0);
}
float3 stillCurrentEdgeInt(int2 p) {
    float2 fp = float2(p) + 0.5;
    float3 res = float3(-1.0, 0.0, 0.0);
    if (stillPxInsideRect(fp)) {
        int2 c = clamp(p, int2(0, 0), int2(int(textureWidth) - 1, int(textureHeight) - 1));
        res = edgeChannels(peerSource.Load(int4(c, int(sourceSlice), 0)));
    }
    return res;
}
float stillCurrentChannelInt(int2 p, uint channel, out bool valid) {
    float2 fp = float2(p) + 0.5;
    valid = stillPxInsideRect(fp);
    float res = 0.0;
    if (valid) {
        int2 c = clamp(p, int2(0, 0), int2(int(textureWidth) - 1, int(textureHeight) - 1));
        res = selectEdgeChannel(edgeChannels(peerSource.Load(int4(c, int(sourceSlice), 0))), channel);
    }
    return res;
}
float stillPrevChannelInt(int2 p, uint channel, out bool valid) {
    float2 fp = float2(p) + 0.5;
    valid = stillPxInsideRect(fp);
    float res = 0.0;
    if (valid) {
        int2 c = clamp(p, int2(0, 0), int2(int(textureWidth) - 1, int(textureHeight) - 1));
        res = selectEdgeChannel(edgeChannels(source.Load(int4(c, int(sourceSliceA), 0))), channel);
    }
    return res;
}
RifeStrokeProbe initStillGradient(float3 c, float3 r, float3 d, float edgeThresh) {
    RifeStrokeProbe probe;
    bool valid = min(c.x, min(r.x, d.x)) >= 0.0;
    float2 gy = float2(r.x - c.x, d.x - c.x);
    float sy = length(gy);
    float2 gcg = float2(r.y - c.y, d.y - c.y);
    float scg = length(gcg);
    float2 gco = float2(r.z - c.z, d.z - c.z);
    float sco = length(gco);
    if (sy >= scg && sy >= sco) {
        probe.gradient = gy; probe.strength = sy; probe.channel = 0u;
    } else if (scg >= sco) {
        probe.gradient = gcg; probe.strength = scg; probe.channel = 1u;
    } else {
        probe.gradient = gco; probe.strength = sco; probe.channel = 2u;
    }
    probe.axis = float2(1.0, 0.0);
    probe.edge = valid && probe.strength >= edgeThresh;
    probe.stroke = false;
    probe.sharpness = 0.0;
    return probe;
}
bool stillEdgesMatchTuned(
    RifeStrokeProbe prevP, RifeStrokeProbe currP,
    float edgeThresh, float matchRatio, bool poseBlurred) {
    float along = dot(prevP.gradient, currP.gradient) / max(prevP.strength * currP.strength, 1.0e-6);
    float minPrev = poseBlurred ? 0.65 * edgeThresh : edgeThresh;
    float alongMin = poseBlurred ? 0.82 : 0.85;
    float prevRatio = poseBlurred ? 0.70 * matchRatio : matchRatio;
    return prevP.edge && currP.edge &&
        currP.strength >= edgeThresh &&
        prevP.strength >= minPrev &&
        along >= alongMin &&
        prevP.strength >= prevRatio * currP.strength &&
        currP.strength >= matchRatio * prevP.strength;
}
void finishStillCurrentProbe(int2 p, float3 chC, float3 chR, float3 chD, inout RifeStrokeProbe probe) {
    float valC = selectEdgeChannel(chC, probe.channel);
    float valR = selectEdgeChannel(chR, probe.channel);
    float valD = selectEdgeChannel(chD, probe.channel);
    probe.axis = abs(probe.gradient.x) >= abs(probe.gradient.y)
        ? float2(sign(probe.gradient.x), 0.0)
        : float2(0.0, sign(probe.gradient.y));
    bool forward = probe.axis.x > 0.0 || probe.axis.y > 0.0;
    float valNext = abs(probe.axis.x) > 0.0 ? valR : valD;
    float nearPlus = forward ? valNext : valC;
    float nearMinus = forward ? valC : valNext;
    int2 iaxis = int2(probe.axis);
    int2 plusAt = forward ? abs(iaxis) : int2(0, 0);
    int2 minusAt = forward ? int2(0, 0) : abs(iaxis);
    bool fpOk = false, fmOk = false;
    float valFp = stillCurrentChannelInt(p + plusAt + 2 * iaxis, probe.channel, fpOk);
    float valFm = stillCurrentChannelInt(p + minusAt - 2 * iaxis, probe.channel, fmOk);
    bool farValid = fpOk && fmOk;
    probe.stroke = farValid && max(nearPlus - valFp, valFm - nearMinus) >= 0.5 * probe.strength;
    float nearRise = nearPlus - nearMinus;
    float spanRise = valFp - valFm;
    probe.sharpness = farValid ? nearRise / max(max(spanRise, nearRise), 1.0e-4) : 0.0;
    [branch] if (!probe.stroke && farValid) {
        int dist = probe.sharpness < 0.5 ? 8 : 5;
        bool fpnOk = false;
        float valFpn = stillCurrentChannelInt(p + plusAt + dist * iaxis, probe.channel, fpnOk);
        if (fpnOk && max(nearPlus, valFp) - valFpn >= 0.5 * probe.strength) {
            probe.stroke = true;
        }
    }
}
bool matchOneStillEdgeLazy(
    float2 basePx, bool mappedOk, int2 pCurr,
    float3 chC, float3 chR, float3 chD,
    inout RifeStrokeProbe nowP, inout bool nowFinished,
    bool poseMode, RifeStillTuning t, out bool isDim, out float dimStrength) {
    isDim = false;
    dimStrength = 1.0;
    bool matched = false;
    [branch] if (mappedOk) {
        float lc = 0.0, lr = 0.0, ld = 0.0;
        bool valid3 = false;
        if (!poseMode) {
            int2 ip = int2(floor(basePx));
            bool vc = false, vr = false, vd = false;
            lc = stillPrevChannelInt(ip, nowP.channel, vc);
            lr = stillPrevChannelInt(ip + int2(1, 0), nowP.channel, vr);
            ld = stillPrevChannelInt(ip + int2(0, 1), nowP.channel, vd);
            valid3 = vc && vr && vd;
        } else {
            bool vc = false, vr = false, vd = false;
            lc = selectEdgeChannel(edgeChannels(sampleFrameAPx(basePx, vc)), nowP.channel);
            lr = selectEdgeChannel(edgeChannels(sampleFrameAPx(basePx + float2(1.0, 0.0), vr)), nowP.channel);
            ld = selectEdgeChannel(edgeChannels(sampleFrameAPx(basePx + float2(0.0, 1.0), vd)), nowP.channel);
            valid3 = vc && vr && vd;
        }
        RifeStrokeProbe beforeP;
        beforeP.gradient = float2(lr - lc, ld - lc);
        beforeP.strength = length(beforeP.gradient);
        beforeP.axis = float2(1.0, 0.0);
        beforeP.edge = valid3 && beforeP.strength >= (poseMode ? 0.65 * t.edgeThresh : t.edgeThresh);
        beforeP.stroke = false;
        beforeP.sharpness = 0.0;
        beforeP.channel = nowP.channel;
        matched = stillEdgesMatchTuned(beforeP, nowP, t.edgeThresh, t.matchRatio, poseMode);
        [branch] if (matched) {
            if (!nowFinished) {
                finishStillCurrentProbe(pCurr, chC, chR, chD, nowP);
                nowFinished = true;
            }
            float weakest = min(beforeP.strength, nowP.strength);
            [branch] if (weakest < t.dimCeiling && nowP.sharpness >= kStillSharp) {
                float2 axis = abs(beforeP.gradient.x) >= abs(beforeP.gradient.y)
                    ? float2(sign(beforeP.gradient.x), 0.0)
                    : float2(0.0, sign(beforeP.gradient.y));
                bool forward = axis.x > 0.0 || axis.y > 0.0;
                float lumaNext = abs(axis.x) > 0.0 ? lr : ld;
                float nearPlus = forward ? lumaNext : lc;
                float nearMinus = forward ? lc : lumaNext;
                float2 plusAt = forward ? abs(axis) : float2(0.0, 0.0);
                float2 minusAt = forward ? float2(0.0, 0.0) : abs(axis);
                float lfp = 0.0, lfm = 0.0;
                bool farOk = false;
                if (!poseMode) {
                    int2 ip = int2(floor(basePx));
                    int2 ia = int2(axis);
                    bool vfp = false, vfm = false;
                    lfp = stillPrevChannelInt(ip + int2(plusAt) + 2 * ia, nowP.channel, vfp);
                    lfm = stillPrevChannelInt(ip + int2(minusAt) - 2 * ia, nowP.channel, vfm);
                    farOk = vfp && vfm;
                } else {
                    bool vfp = false, vfm = false;
                    lfp = selectEdgeChannel(edgeChannels(sampleFrameAPx(basePx + plusAt + 2.0 * axis, vfp)), nowP.channel);
                    lfm = selectEdgeChannel(edgeChannels(sampleFrameAPx(basePx + minusAt - 2.0 * axis, vfm)), nowP.channel);
                    farOk = vfp && vfm;
                }
                float nearRise = nearPlus - nearMinus;
                float spanRise = lfp - lfm;
                float bSharp = farOk ? nearRise / max(max(spanRise, nearRise), 1.0e-4) : 0.0;
                if (bSharp >= kStillSharp) {
                    isDim = true;
                    dimStrength = weakest;
                }
            }
        }
    }
    return matched;
}
RifeStillMatch matchStillEdgesLazy(
    float2 baseEven, bool okEven, int2 pEven, float3 c0, float3 r0, float3 d0,
    float2 baseOdd, bool okOdd, int2 pOdd, float3 c1, float3 r1, float3 d1,
    inout RifeStrokeProbe nowP, inout bool nowFinished,
    inout RifeStrokeProbe nowOdd, inout bool nowOddFinished,
    bool poseMode, RifeStillTuning t) {
    RifeStillMatch m;
    m.matched = false; m.stroke = false; m.dim = false; m.dimStrength = 1.0;
    bool bright = false;
    [branch] if (nowP.edge) {
        bool dim0 = false; float ds0 = 1.0;
        m.matched = matchOneStillEdgeLazy(baseEven, okEven, pEven, c0, r0, d0, nowP, nowFinished, poseMode, t, dim0, ds0);
        m.stroke = m.matched && nowP.stroke;
        if (m.matched && dim0) { m.dim = true; m.dimStrength = min(m.dimStrength, ds0); }
        else if (m.matched) { bright = true; }
    }
    [branch] if (nowOdd.edge) {
        bool dim1 = false; float ds1 = 1.0;
        bool matchedOdd = matchOneStillEdgeLazy(baseOdd, okOdd, pOdd, c1, r1, d1, nowOdd, nowOddFinished, poseMode, t, dim1, ds1);
        m.stroke = m.stroke || (matchedOdd && nowOdd.stroke);
        m.matched = m.matched || matchedOdd;
        if (matchedOdd && dim1) { m.dim = true; m.dimStrength = min(m.dimStrength, ds1); }
        else if (matchedOdd) { bright = true; }
    }
    m.dim = m.dim && !bright;
    return m;
}
bool stillMovedEdgeMatches(float2 bPx, RifeStrokeProbe nowP, bool poseMode, RifeStillTuning t) {
    float2 baseA = bPx;
    bool mappedOk = true;
    if (poseMode) {
        baseA = mapStillBToA(bPx, mappedOk);
    }
    bool matched = false;
    [branch] if (mappedOk) {
        bool vc = false, vr = false, vd = false;
        float lc = selectEdgeChannel(edgeChannels(sampleFrameAPx(baseA, vc)), nowP.channel);
        float lr = selectEdgeChannel(edgeChannels(sampleFrameAPx(baseA + float2(1.0, 0.0), vr)), nowP.channel);
        float ld = selectEdgeChannel(edgeChannels(sampleFrameAPx(baseA + float2(0.0, 1.0), vd)), nowP.channel);
        RifeStrokeProbe movedP;
        movedP.gradient = float2(lr - lc, ld - lc);
        movedP.strength = length(movedP.gradient);
        movedP.axis = float2(1.0, 0.0);
        movedP.edge = vc && vr && vd && movedP.strength >= t.edgeThresh;
        movedP.stroke = false;
        movedP.sharpness = 0.0;
        movedP.channel = nowP.channel;
        matched = stillEdgesMatchTuned(movedP, nowP, t.edgeThresh, t.matchRatio, false);
    }
    return matched;
}
void measureStillErrorsRife(
    float2 bPx, float2 residual, float poseShift, bool helmet, bool poseIdentity,
    out bool judged, out float stillError, out float movedError,
    out float bestTapStill, out float bestTapMoved) {
    stillError = 0.0; movedError = 0.0;
    bestTapStill = 1.0; bestTapMoved = 0.0;
    float bestTapGain = -1.0;
    float poseError = 0.0;
    judged = true;
    bool poseValid = helmet && poseShift >= 2.0;
    bool flowValid = true;
    [loop] for (uint tap = 0u; tap < 3u; ++tap) {
        float2 at = bPx + float2(tap == 1u ? 1.0 : 0.0, tap == 2u ? 1.0 : 0.0);
        bool bOk = false, aStillOk = false, aMovedOk = false;
        float4 bCol = sampleFrameBPx(at, bOk);
        float2 aStillCoord = (helmet || poseIdentity) ? at : mapStillBToA(at, aStillOk);
        bool aStillSampleOk = false;
        float4 aStillCol = sampleFrameAPx(aStillCoord, aStillSampleOk);
        aStillOk = (helmet || poseIdentity) ? aStillSampleOk : (aStillOk && aStillSampleOk);
        float2 aMovedCoord = poseIdentity ? (at + residual) : mapStillBToA(at + residual, aMovedOk);
        bool aMovedSampleOk = false;
        float4 aMovedCol = sampleFrameAPx(aMovedCoord, aMovedSampleOk);
        aMovedOk = poseIdentity ? aMovedSampleOk : (aMovedOk && aMovedSampleOk);
        judged = judged && bOk && aStillOk;
        flowValid = flowValid && aMovedOk;
        float ts = hudRgbError(aStillCol, bCol);
        float tm = hudRgbError(aMovedCol, bCol);
        stillError += ts;
        movedError += tm;
        float tapEffMoved = tm;
        [branch] if (poseValid) {
            bool mpOk = false, psOk = false;
            float2 aPoseCoord = mapStillBToA(at, mpOk);
            float4 aPoseCol = sampleFrameAPx(aPoseCoord, psOk);
            poseValid = mpOk && psOk;
            float tp = hudRgbError(aPoseCol, bCol);
            poseError += tp;
            tapEffMoved = flowValid ? min(tm, tp) : tp;
        }
        float gain = tapEffMoved - ts;
        if (gain > bestTapGain) {
            bestTapGain = gain;
            bestTapStill = ts;
            bestTapMoved = tapEffMoved;
        }
    }
    judged = judged && (flowValid || poseValid);
    movedError = flowValid && poseValid ? min(movedError, poseError)
        : poseValid ? poseError : movedError;
}
uint judgeStillAgeFromErrors(
    bool helmet, RifeStillMatch m, bool movedEdge, bool parallelToMotion,
    bool judged, float stillError, float movedError,
    float bestTapStill, float bestTapMoved, uint prevAge, RifeStillTuning t) {
    float share = m.dim ? max(t.movedRatio, 0.5) : t.movedRatio;
    float margin = m.dim ? 3.0 * 0.1 * m.dimStrength : 3.0 * 2.0 / 255.0;
    bool strictStill = stillError + margin <= share * movedError;
    bool strokeStill = !movedEdge && m.stroke &&
        bestTapMoved >= t.strokeBtMin &&
        bestTapStill + t.strokeBtMargin <= t.strokeBtRatio * bestTapMoved &&
        stillError <= t.strokeErrRatio * movedError;
    bool stillWins = helmet ? judged && (strictStill || strokeStill)
                            : judged && !movedEdge && stillError <= t.cockpitRatio * movedError;
    bool preserveParallel = parallelToMotion && prevAge >= t.agePairs;
    bool movedWins = !preserveParallel &&
        (helmet ? judged && 2.0 * movedError + margin <= stillError && !strokeStill
                : judged && movedEdge && movedError <= stillError);
    uint nextAge = prevAge + 1u;
    if (nextAge >= t.agePairs && nextAge < t.ageBoost) {
        nextAge = t.ageBoost;
    }
    return stillWins ? min(nextAge, 15u) : movedWins ? 0u : prevAge;
}

#ifdef XRFG_RIFE_CS
groupshared float3 gsStillCurrEdge[17][17];
groupshared uint gsStillPrevTile;

[numthreads(8, 8, 1)]
void buildStillMask(uint3 id : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID) {
    uint2 size = stillMaskSize();
    if (size.x == 0u || size.y == 0u) return;
    RifeStillTuning t = loadRifeStillTuning();
    uint sliceBase = hudEyeIndex() * kRifeStillSlices;
    uint ageReadSlice = sliceBase + 2u + hudAgeParity();
    uint ageWriteSlice = sliceBase + 3u - hudAgeParity();
    uint2 rectMinHalf = uint2(floor(max(sourceRect.xy, float2(0.0, 0.0)) * 0.5));
    uint2 maskXy = rectMinHalf + id.xy;
    int2 groupBase = int2(rectMinHalf + gid.xy * 8u) * 2;
    if (gtid.x == 0u && gtid.y == 0u) {
        uint2 m3Size = (size + 7u) >> 3u;
        uint2 tile = min((rectMinHalf + gid.xy * 8u) >> 3u, max(m3Size, uint2(1u, 1u)) - 1u);
        gsStillPrevTile = stillMaskMip3Uav[uint3(tile, sliceBase)] & 19u;
    }
    uint lx = gtid.x * 2u;
    uint ly = gtid.y * 2u;
    int2 p0 = groupBase + int2(int(lx), int(ly));
    bool groupInterior = float(groupBase.x) >= sourceRect.x && float(groupBase.y) >= sourceRect.y &&
        float(groupBase.x + 16) <= min(sourceRect.x + sourceRect.z - 1.0, float(textureWidth) - 1.0) &&
        float(groupBase.y + 16) <= min(sourceRect.y + sourceRect.w - 1.0, float(textureHeight) - 1.0);
    if (groupInterior) {
        gsStillCurrEdge[ly][lx] = edgeChannels(peerSource.Load(int4(p0, int(sourceSlice), 0)));
        gsStillCurrEdge[ly][lx + 1u] = edgeChannels(peerSource.Load(int4(p0 + int2(1, 0), int(sourceSlice), 0)));
        gsStillCurrEdge[ly + 1u][lx] = edgeChannels(peerSource.Load(int4(p0 + int2(0, 1), int(sourceSlice), 0)));
        gsStillCurrEdge[ly + 1u][lx + 1u] = edgeChannels(peerSource.Load(int4(p0 + int2(1, 1), int(sourceSlice), 0)));
        if (gtid.x == 7u) {
            gsStillCurrEdge[ly][16] = edgeChannels(peerSource.Load(int4(groupBase + int2(16, int(ly)), int(sourceSlice), 0)));
            gsStillCurrEdge[ly + 1u][16] = edgeChannels(peerSource.Load(int4(groupBase + int2(16, int(ly + 1u)), int(sourceSlice), 0)));
        }
        if (gtid.y == 7u) {
            gsStillCurrEdge[16][lx] = edgeChannels(peerSource.Load(int4(groupBase + int2(int(lx), 16), int(sourceSlice), 0)));
            gsStillCurrEdge[16][lx + 1u] = edgeChannels(peerSource.Load(int4(groupBase + int2(int(lx + 1u), 16), int(sourceSlice), 0)));
        }
    } else {
        gsStillCurrEdge[ly][lx] = stillCurrentEdgeInt(p0);
        gsStillCurrEdge[ly][lx + 1u] = stillCurrentEdgeInt(p0 + int2(1, 0));
        gsStillCurrEdge[ly + 1u][lx] = stillCurrentEdgeInt(p0 + int2(0, 1));
        gsStillCurrEdge[ly + 1u][lx + 1u] = stillCurrentEdgeInt(p0 + int2(1, 1));
        if (gtid.x == 7u) {
            gsStillCurrEdge[ly][16] = stillCurrentEdgeInt(groupBase + int2(16, int(ly)));
            gsStillCurrEdge[ly + 1u][16] = stillCurrentEdgeInt(groupBase + int2(16, int(ly + 1u)));
        }
        if (gtid.y == 7u) {
            gsStillCurrEdge[16][lx] = stillCurrentEdgeInt(groupBase + int2(int(lx), 16));
            gsStillCurrEdge[16][lx + 1u] = stillCurrentEdgeInt(groupBase + int2(int(lx + 1u), 16));
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (maskXy.x >= size.x || maskXy.y >= size.y) return;
    float2 pixel = float2(maskXy) * 2.0 + 0.5;
    if (!stillPxInsideRect(pixel)) return;

    uint prevTile = gsStillPrevTile;
    if ((rectMinHalf.x & 7u) != 0u || (rectMinHalf.y & 7u) != 0u) {
        prevTile = stillMaskMip3Uav[uint3(maskXy >> 3u, sliceBase)] & 19u;
    }

    float3 c0 = gsStillCurrEdge[ly][lx], r0 = gsStillCurrEdge[ly][lx + 1u], d0 = gsStillCurrEdge[ly + 1u][lx];
    float3 c1 = gsStillCurrEdge[ly + 1u][lx + 1u], r1 = gsStillCurrEdge[ly + 1u][lx + 2u], d1 = gsStillCurrEdge[ly + 2u][lx + 1u];
    float3 origD0 = d0;
    float peakLuma = max(max(c0.x, r0.x), max(d0.x, c1.x));
    int2 pEven = p0;
    float2 pxEven = pixel;
    RifeStrokeProbe nowP = initStillGradient(c0, r0, d0, t.edgeThresh);
    if (!nowP.edge && peakLuma >= t.subcellPeak) {
        float3 cTrR = gsStillCurrEdge[ly][lx + 2u];
        RifeStrokeProbe tr = initStillGradient(r0, cTrR, c1, t.edgeThresh);
        if (tr.edge && tr.strength >= t.subcellStr) {
            nowP = tr; pEven = p0 + int2(1, 0); pxEven = pixel + float2(1.0, 0.0);
            c0 = r0; r0 = cTrR; d0 = c1;
        }
    }
    int2 pOdd = p0 + int2(1, 1);
    float2 pxOdd = pixel + float2(1.0, 1.0);
    RifeStrokeProbe nowOdd = initStillGradient(c1, r1, d1, t.edgeThresh);
    if (!nowOdd.edge && peakLuma >= t.subcellPeak) {
        float3 cBlD = gsStillCurrEdge[ly + 2u][lx];
        RifeStrokeProbe bl = initStillGradient(origD0, c1, cBlD, t.edgeThresh);
        if (bl.edge && bl.strength >= t.subcellStr) {
            nowOdd = bl; pOdd = p0 + int2(0, 1); pxOdd = pixel + float2(0.0, 1.0);
            float3 origC1 = c1; c1 = origD0; r1 = origC1; d1 = cBlD;
        }
    }

    [branch] if (!nowP.edge && !nowOdd.edge) {
        uint decayed = 0u;
        uint aliveMarker = 0u;
        [branch] if (prevTile != 0u) {
            uint ownPrev = stillMaskMip0Uav[uint3(maskXy, ageReadSlice)];
            uint ph = ownPrev & 15u;
            uint pc = ownPrev >> 4u;
            ph = ph > 1u ? ph - 1u : 0u;
            pc = pc > 1u ? pc - 1u : 0u;
            decayed = ph | (pc << 4u);
            if (ph >= t.agePairs || pc >= t.agePairs) aliveMarker = kStillAgeAliveBit;
        }
        stillMaskMip0Uav[uint3(maskXy, sliceBase)] = aliveMarker;
        stillMaskMip0Uav[uint3(maskXy, ageWriteSlice)] = decayed;
        return;
    }

    bool nowFinished = false, nowOddFinished = false;
    RifeStillMatch helmet = matchStillEdgesLazy(
        pxEven, true, pEven, c0, r0, d0, pxOdd, true, pOdd, c1, r1, d1,
        nowP, nowFinished, nowOdd, nowOddFinished, false, t);
    bool poseIdentity = all(abs(rotation.xyz) < 1.0e-5) && all(abs(sourceFov - sourceFovA) < 1.0e-5);
    bool poseOk = true;
    float2 poseMapped = pixel;
    float poseShift = 0.0;
    [branch] if (!poseIdentity) {
        poseMapped = mapStillBToA(pixel, poseOk);
        poseShift = poseOk ? length(poseMapped - pixel) : 0.0;
    }
    RifeStillMatch cockpit = helmet;
    [branch] if (poseShift >= 0.5) {
        cockpit = matchStillEdgesLazy(
            poseMapped + (pxEven - pixel), poseOk, pEven, c0, r0, d0,
            poseMapped + (pxOdd - pixel), poseOk, pOdd, c1, r1, d1,
            nowP, nowFinished, nowOdd, nowOddFinished, true, t);
    }

    uint helmetAge = 0u, cockpitAge = 0u;
    [branch] if (helmet.matched || cockpit.matched) {
        uint ownPrevByte = stillMaskMip0Uav[uint3(maskXy, ageReadSlice)];
        uint prevHelmet = ownPrevByte & 15u;
        uint prevCockpit = 0u;
        if (cockpit.matched) {
            if (poseIdentity) {
                prevCockpit = ownPrevByte >> 4u;
            } else if (poseOk) {
                int2 prevTexel = clamp(int2(floor(poseMapped * 0.5)), int2(0, 0), int2(size) - int2(1, 1));
                prevCockpit = stillMaskMip0Uav[uint3(prevTexel, ageReadSlice)] >> 4u;
            }
        }
        if (!helmet.matched && prevTile != 0u) {
            helmetAge = prevHelmet > 1u ? prevHelmet - 1u : 0u;
        }
        // Background velocity: prefer DLSS game motion when bound; otherwise
        // use RIFE's own pose-compensated neural optical flow (works in all games).
        float2 residual = float2(0.0, 0.0);
        if (hudHasGameMv()) {
            int2 mvTexel = int2(0, 0);
            bool mvOk = false;
            float2 mv = sampleGameMotionPx(pixel, mvTexel, mvOk);
            if (mvOk) {
                if (poseIdentity) {
                    if (stillPxInsideRect(pixel + mv)) residual = mv;
                } else {
                    bool cfOk = false;
                    float2 cameFrom = mapStillAToB(pixel + mv, cfOk);
                    residual = cfOk ? (cameFrom - pixel) : float2(0.0, 0.0);
                }
            }
        } else {
            float2 vB = (pixel - sourceRect.xy) / max(sourceRect.zw, float2(1.0, 1.0));
            float3 rayB = float3(lerp(sourceFov.x, sourceFov.y, vB.x), lerp(sourceFov.z, sourceFov.w, vB.y), -1.0);
            rayB += 2.0 * cross(refRotation.xyz, cross(refRotation.xyz, rayB) + refRotation.w * rayB);
            float2 pRefProj = rayB.xy / max(-rayB.z, 1e-6);
            float2 refUv = (pRefProj - float2(targetFov.x, targetFov.z)) / float2(targetFov.y - targetFov.x, targetFov.w - targetFov.z);
            float4 fRef = sampleFlowBilinear(refUv * float2(workWidth, workHeight) - 0.5);
            residual = (fRef.xy - fRef.zw) * (sourceRect.zw / max(float2(workWidth, workHeight), float2(1.0, 1.0)));
        }
        float resLen = length(residual);
        bool residualMoved = resLen >= 1.0;
        bool movedEdge = false;
        bool parallelToMotion = false;
        [branch] if (residualMoved) {
            float2 resDir = residual / resLen;
            [branch] if (nowP.edge) {
                movedEdge = stillMovedEdgeMatches(pxEven + residual, nowP, !poseIdentity, t);
                if (movedEdge) parallelToMotion = abs(dot(nowP.gradient, resDir)) < 0.35 * nowP.strength;
            }
            [branch] if (nowOdd.edge && !movedEdge) {
                movedEdge = stillMovedEdgeMatches(pxOdd + residual, nowOdd, !poseIdentity, t);
                if (movedEdge) parallelToMotion = abs(dot(nowOdd.gradient, resDir)) < 0.35 * nowOdd.strength;
            }
        }
        [branch] if (poseIdentity && helmet.matched && cockpit.matched) {
            if (!residualMoved) {
                helmetAge = prevHelmet;
                cockpitAge = prevCockpit;
            } else {
                bool sharedJudged = false;
                float sharedStill = 0.0, sharedMoved = 0.0, sharedBtStill = 0.0, sharedBtMoved = 0.0;
                measureStillErrorsRife(pixel, residual, 0.0, true, true,
                    sharedJudged, sharedStill, sharedMoved, sharedBtStill, sharedBtMoved);
                helmetAge = judgeStillAgeFromErrors(true, helmet, movedEdge, parallelToMotion,
                    sharedJudged, sharedStill, sharedMoved, sharedBtStill, sharedBtMoved, prevHelmet, t);
                cockpitAge = judgeStillAgeFromErrors(false, cockpit, movedEdge, parallelToMotion,
                    sharedJudged, sharedStill, sharedMoved, sharedBtStill, sharedBtMoved, prevCockpit, t);
            }
        } else {
            [branch] if (helmet.matched) {
                if (residualMoved || poseShift >= 1.0) {
                    bool j = false; float se = 0.0, me = 0.0, bts = 0.0, btm = 0.0;
                    measureStillErrorsRife(pixel, residual, poseShift, true, poseIdentity, j, se, me, bts, btm);
                    helmetAge = judgeStillAgeFromErrors(true, helmet, movedEdge, parallelToMotion, j, se, me, bts, btm, prevHelmet, t);
                } else {
                    helmetAge = prevHelmet;
                }
            }
            [branch] if (cockpit.matched) {
                if (residualMoved) {
                    bool j = false; float se = 0.0, me = 0.0, bts = 0.0, btm = 0.0;
                    measureStillErrorsRife(pixel, residual, poseShift, false, poseIdentity, j, se, me, bts, btm);
                    cockpitAge = judgeStillAgeFromErrors(false, cockpit, movedEdge, parallelToMotion, j, se, me, bts, btm, prevCockpit, t);
                } else {
                    cockpitAge = prevCockpit;
                }
            }
        }
    } else if (prevTile != 0u) {
        uint ownPrevByte = stillMaskMip0Uav[uint3(maskXy, ageReadSlice)];
        uint ph = ownPrevByte & 15u;
        uint pc = ownPrevByte >> 4u;
        helmetAge = ph > 1u ? ph - 1u : 0u;
        cockpitAge = pc > 1u ? pc - 1u : 0u;
    }

    uint word = 0u;
    bool helmetReady = helmet.matched && helmetAge >= t.agePairs + (helmet.stroke ? 0u : 1u);
    bool cockpitReady = cockpit.matched && cockpitAge >= t.agePairs + (cockpit.stroke ? 0u : 1u);
    float maxStrength = max(nowP.strength, nowOdd.strength);
    float maxSharpness = max(nowP.sharpness, nowOdd.sharpness);
    if (cockpitReady && (!helmetReady || (poseShift >= 1.0 && cockpitAge > helmetAge))) {
        bool bright = !cockpit.dim && peakLuma >= 0.25 && maxStrength >= 0.08;
        bool isStep = !cockpit.stroke && maxSharpness >= 0.45;
        word = stillMaskPackFlags(true, bright, isStep);
    } else if (helmetReady) {
        bool bright = !helmet.dim && peakLuma >= 0.25 && maxStrength >= 0.08;
        bool isStep = !helmet.stroke && maxSharpness >= 0.45;
        word = stillMaskPackFlags(false, bright, isStep);
    } else if (helmetAge >= t.agePairs || cockpitAge >= t.agePairs) {
        word = kStillAgeAliveBit;
    }
    stillMaskMip0Uav[uint3(maskXy, sliceBase)] = word;
    stillMaskMip0Uav[uint3(maskXy, ageWriteSlice)] = helmetAge | (cockpitAge << 4u);
}

groupshared uint gsStillDilate[14][14];
groupshared uint gsStillTileAny;
groupshared uint gsStillOutBits;
groupshared uint gsStillCoarseHint;

[numthreads(8, 8, 1)]
void dilateStillMask(uint3 id : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID) {
    uint2 size = stillMaskSize();
    if (size.x == 0u || size.y == 0u) return;
    int2 limit = int2(size) - int2(1, 1);
    int2 groupOrigin = int2(gid.xy) * 8 - int2(3, 3);
    uint flatTid = gtid.y * 8u + gtid.x;
    uint sliceBase = hudEyeIndex() * kRifeStillSlices;
    uint margin = hudMarginMode();
    if (flatTid == 0u) {
        uint2 m4Size = (size + 15u) >> 4u;
        uint2 m4Coord = min(gid.xy >> 1u, max(m4Size, uint2(1u, 1u)) - 1u);
        gsStillCoarseHint = stillMaskMip4Uav[uint3(m4Coord, sliceBase + 1u)];
        gsStillTileAny = 0u;
        gsStillOutBits = 0u;
    }
    GroupMemoryBarrierWithGroupSync();

    uint localAny = 0u;
    for (uint idx = flatTid; idx < 100u; idx += 64u) {
        int2 loc = int2(idx % 10u, idx / 10u) + int2(2, 2);
        int2 texel = clamp(groupOrigin + loc, int2(0, 0), limit);
        uint v = stillMaskMip0Uav[uint3(texel, sliceBase)];
        gsStillDilate[loc.y][loc.x] = v;
        localAny |= v;
    }
    if (localAny != 0u) InterlockedOr(gsStillTileAny, localAny);
    GroupMemoryBarrierWithGroupSync();

    uint tileAny = gsStillTileAny;
    uint outerMask4 = margin >= 2u ? kStillValidBit : kStillBrightBit;
    bool needOuter4 = (margin >= 1u) && (((tileAny & outerMask4) != 0u) || ((gsStillCoarseHint & 3u) != 0u));
    bool needOuter6 = (margin >= 3u) && (((tileAny & kStillBrightBit) != 0u) || ((gsStillCoarseHint & 3u) != 0u));

    if (needOuter4 && flatTid < 44u) {
        int2 loc;
        if (flatTid < 12u) loc = int2(int(flatTid) + 1, 1);
        else if (flatTid < 24u) loc = int2(int(flatTid - 12u) + 1, 12);
        else if (flatTid < 34u) loc = int2(1, int(flatTid - 24u) + 2);
        else loc = int2(12, int(flatTid - 34u) + 2);
        int2 texel = clamp(groupOrigin + loc, int2(0, 0), limit);
        gsStillDilate[loc.y][loc.x] = stillMaskMip0Uav[uint3(texel, sliceBase)];
    }
    if (needOuter6 && flatTid < 52u) {
        int2 loc;
        if (flatTid < 14u) loc = int2(int(flatTid), 0);
        else if (flatTid < 28u) loc = int2(int(flatTid - 14u), 13);
        else if (flatTid < 40u) loc = int2(0, int(flatTid - 28u) + 1);
        else loc = int2(13, int(flatTid - 40u) + 1);
        int2 texel = clamp(groupOrigin + loc, int2(0, 0), limit);
        gsStillDilate[loc.y][loc.x] = stillMaskMip0Uav[uint3(texel, sliceBase)];
    }
    GroupMemoryBarrierWithGroupSync();

    if (id.x < size.x && id.y < size.y) {
        uint grown = 0u;
        uint aliveBit = 0u;
        [branch] if (tileAny != 0u || needOuter4) {
            uint center = gsStillDilate[gtid.y + 3u][gtid.x + 3u];
            grown = (center & kStillValidBit) != 0u ? center : 0u;
            aliveBit = (center & kStillAgeAliveBit) != 0u ? 16u : 0u;
            uint stepCount = 0u;
            if ((tileAny & kStillStepBit) != 0u) {
                [unroll] for (uint dy = 2u; dy <= 4u; ++dy) {
                    [unroll] for (uint dx = 2u; dx <= 4u; ++dx) {
                        if ((gsStillDilate[gtid.y + dy][gtid.x + dx] & kStillStepBit) != 0u) ++stepCount;
                    }
                }
                if (stepCount < 3u) grown &= ~kStillStepBit;
            }
            if (grown == 0u && (tileAny & kStillValidBit) != 0u) {
                uint inner = 0u;
                uint innerFlags = 0u;
                [unroll] for (uint dy = 2u; dy <= 4u; ++dy) {
                    [unroll] for (uint dx = 2u; dx <= 4u; ++dx) {
                        uint n = gsStillDilate[gtid.y + dy][gtid.x + dx];
                        if ((n & kStillValidBit) != 0u) {
                            if (inner == 0u) inner = n;
                            innerFlags |= (n & (kStillBrightBit | kStillStepBit));
                        }
                    }
                }
                if (inner != 0u) {
                    if (stepCount < 3u) innerFlags &= ~kStillStepBit;
                    grown = (inner & (kStillValidBit | kStillCockpitBit)) | kStillInnerBit | innerFlags;
                }
            }
            if (grown == 0u && needOuter4) {
                uint outer = 0u;
                [unroll] for (uint d = 0u; d <= 4u; ++d) {
                    uint n0 = gsStillDilate[gtid.y + 1u][gtid.x + 1u + d];
                    uint n1 = gsStillDilate[gtid.y + 5u][gtid.x + 1u + d];
                    if (outer == 0u && (n0 & outerMask4) != 0u) outer = n0;
                    if (outer == 0u && (n1 & outerMask4) != 0u) outer = n1;
                }
                [unroll] for (uint r = 1u; r <= 3u; ++r) {
                    uint n2 = gsStillDilate[gtid.y + 1u + r][gtid.x + 1u];
                    uint n3 = gsStillDilate[gtid.y + 1u + r][gtid.x + 5u];
                    if (outer == 0u && (n2 & outerMask4) != 0u) outer = n2;
                    if (outer == 0u && (n3 & outerMask4) != 0u) outer = n3;
                }
                if (outer != 0u) grown = outer & (kStillValidBit | kStillCockpitBit | kStillBrightBit);
            }
            if (grown == 0u && needOuter6) {
                uint outer6 = 0u;
                [unroll] for (uint d = 0u; d <= 6u; ++d) {
                    uint n0 = gsStillDilate[gtid.y][gtid.x + d];
                    uint n1 = gsStillDilate[gtid.y + 6u][gtid.x + d];
                    if (outer6 == 0u && (n0 & kStillBrightBit) != 0u) outer6 = n0;
                    if (outer6 == 0u && (n1 & kStillBrightBit) != 0u) outer6 = n1;
                }
                [unroll] for (uint r = 1u; r <= 5u; ++r) {
                    uint n2 = gsStillDilate[gtid.y + r][gtid.x];
                    uint n3 = gsStillDilate[gtid.y + r][gtid.x + 6u];
                    if (outer6 == 0u && (n2 & kStillBrightBit) != 0u) outer6 = n2;
                    if (outer6 == 0u && (n3 & kStillBrightBit) != 0u) outer6 = n3;
                }
                if (outer6 != 0u) grown = (outer6 & (kStillValidBit | kStillCockpitBit)) | kStillBrightBit;
            }
        }
        stillMaskMip0Uav[uint3(id.xy, sliceBase + 1u)] = grown;
        uint tier = stillMaskTier(grown);
        bool isStep = (grown & kStillStepBit) != 0u;
        uint bits = aliveBit |
               (tier == kStillHelmet ? (1u | (isStep ? 4u : 0u)) : 0u) |
               (tier == kStillCockpit ? (2u | (isStep ? 8u : 0u)) : 0u);
        if (bits != 0u) InterlockedOr(gsStillOutBits, bits);
    }
    GroupMemoryBarrierWithGroupSync();
    if (flatTid == 0u) {
        stillMaskMip3Uav[uint3(gid.xy, sliceBase)] = gsStillOutBits;
    }
}

groupshared uint gsStillM4[12][12];

[numthreads(8, 8, 1)]
void buildStillMaskCoarse(uint3 id : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID) {
    uint2 size = stillMaskSize();
    if (size.x == 0u || size.y == 0u) return;
    uint2 m3Size = (size + 7u) >> 3u;
    uint2 m4Size = (size + 15u) >> 4u;
    int2 m4Origin = int2(gid.xy) * 8 - int2(2, 2);
    uint flatTid = gtid.y * 8u + gtid.x;
    uint sliceBase = hudEyeIndex() * kRifeStillSlices;
    for (uint idx = flatTid; idx < 144u; idx += 64u) {
        int2 loc = int2(idx % 12u, idx / 12u);
        int2 c = m4Origin + loc;
        uint v = 0u;
        if (c.x >= 0 && c.y >= 0 && uint(c.x) < m4Size.x && uint(c.y) < m4Size.y) {
            uint2 b = uint2(c) * 2u;
            v = stillMaskMip3Uav[uint3(b, sliceBase)];
            if (b.x + 1u < m3Size.x) v |= stillMaskMip3Uav[uint3(b + uint2(1u, 0u), sliceBase)];
            if (b.y + 1u < m3Size.y) v |= stillMaskMip3Uav[uint3(b + uint2(0u, 1u), sliceBase)];
            if (b.x + 1u < m3Size.x && b.y + 1u < m3Size.y) v |= stillMaskMip3Uav[uint3(b + uint2(1u, 1u), sliceBase)];
        }
        gsStillM4[loc.y][loc.x] = v;
    }
    GroupMemoryBarrierWithGroupSync();

    if (id.x >= m4Size.x || id.y >= m4Size.y) return;
    uint exact = gsStillM4[gtid.y + 2u][gtid.x + 2u];
    uint dil3 = 0u;
    [unroll] for (uint dy = 1u; dy <= 3u; ++dy) {
        [unroll] for (uint dx = 1u; dx <= 3u; ++dx) {
            dil3 |= gsStillM4[gtid.y + dy][gtid.x + dx];
        }
    }
    uint dil5 = dil3;
    [unroll] for (uint d = 0u; d <= 4u; ++d) {
        dil5 |= gsStillM4[gtid.y][gtid.x + d];
        dil5 |= gsStillM4[gtid.y + 4u][gtid.x + d];
    }
    [unroll] for (uint r = 1u; r <= 3u; ++r) {
        dil5 |= gsStillM4[gtid.y + r][gtid.x];
        dil5 |= gsStillM4[gtid.y + r][gtid.x + 4u];
    }
    stillMaskMip4Uav[uint3(id.xy, sliceBase + 0u)] = exact;
    stillMaskMip4Uav[uint3(id.xy, sliceBase + 1u)] = dil3;
    stillMaskMip4Uav[uint3(id.xy, sliceBase + 2u)] = (dil5 & 15u) | ((exact & 3u) << 4u) | ((dil3 & 3u) << 6u);
}

groupshared uint gsStillGlobal[256];

[numthreads(16, 16, 1)]
void reduceStillMaskGlobal(uint3 gtid : SV_GroupThreadID) {
    uint2 size = stillMaskSize();
    if (size.x == 0u || size.y == 0u) return;
    uint2 m4Size = (size + 15u) >> 4u;
    uint sliceBase = hudEyeIndex() * kRifeStillSlices;
    uint bits = 0u;
    for (uint y = gtid.y; y < m4Size.y; y += 16u) {
        for (uint x = gtid.x; x < m4Size.x; x += 16u) {
            bits |= stillMaskMip4Uav[uint3(x, y, sliceBase + 0u)];
        }
    }
    uint tid = gtid.y * 16u + gtid.x;
    gsStillGlobal[tid] = bits;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint stride = 128u; stride > 0u; stride >>= 1u) {
        if (tid < stride) gsStillGlobal[tid] |= gsStillGlobal[tid + stride];
        GroupMemoryBarrierWithGroupSync();
    }
    if (tid == 0u) {
        stillMaskMip4Uav[uint3(0u, 0u, sliceBase + 3u)] = gsStillGlobal[0];
    }
}
#endif

float4 unpack(Vertex v):SV_Target {
    float fracT = outputFraction();
    float validA0 = 1.0, validB0 = 1.0;
    float2 uvA0 = sourceUV(v.uv, rotationA, sourceFovA, validA0);
    float2 uvB0 = sourceUV(v.uv, rotation, sourceFov, validB0);
    float bothValid = min(validA0, validB0);
    float2 texSizeF = float2(textureWidth, textureHeight);
    float2 invTex = 1.0 / texSizeF;

    // HUD Fix (StillMask): fast coarse Mip-4 check & analytic hold for helmet/cockpit strokes.
    uint hudGlobalBits = 0u;
    uint hudSliceBase = hudEyeIndex() * kRifeStillSlices;
    int2 stillMax = max(int2(stillMaskSize()) - int2(1, 1), int2(0, 0));
    float2 outBPx = uvB0 * texSizeF;
    float2 outRawPx = sourceRect.xy + v.uv * sourceRect.zw;
    int2 hudC0 = int2(0, 0);
    uint hudPxCoarse = 0u;
    int2 hudCRaw = int2(0, 0);
    uint hudRawCoarse = 0u;
    [branch] if (hudFixEnabled() && stillDims != 0u) {
        hudGlobalBits = stillMaskCoarseSrv(int2(0, 0), hudSliceBase, 3u) & 15u;
        [branch] if (hudGlobalBits != 0u) {
            int2 bTexel = stillMaskTexel(outBPx, stillMax);
            hudC0 = bTexel >> 4;
            hudPxCoarse = stillMaskCoarseSrv(hudC0, hudSliceBase, 2u);
            uint pxExact = (hudPxCoarse >> 4u) & 3u;
            uint stillWord = 0u;
            float2 hudSourcePx = outRawPx;
            [branch] if ((hudGlobalBits & 1u) != 0u) {
                bool bIsIdentity = all(abs(rotation.xyz) < 1.0e-5);
                if (bIsIdentity) {
                    float2 aPosePx = uvA0 * texSizeF;
                    hudSourcePx = outRawPx - (1.0 - fracT) * (aPosePx - outRawPx);
                }
                int2 hudTexel = stillMaskTexel(hudSourcePx, stillMax);
                hudCRaw = hudTexel >> 4;
                hudRawCoarse = all(hudCRaw == hudC0) ? hudPxCoarse : stillMaskCoarseSrv(hudCRaw, hudSliceBase, 2u);
                if (((hudRawCoarse >> 4u) & 1u) != 0u) {
                    uint hw = stillMaskWordSrv(hudTexel, hudSliceBase, true);
                    if (stillMaskTier(hw) == kStillHelmet && (hw & kStillInnerBit) != 0u) {
                        stillWord = hw;
                    }
                }
            }
            if (stillWord == 0u && ((pxExact & 2u) != 0u)) {
                uint cw = stillMaskWordSrv(bTexel, hudSliceBase, true);
                if (stillMaskTier(cw) == kStillCockpit && (cw & kStillInnerBit) != 0u) {
                    stillWord = cw;
                }
            }
            if ((stillWord & kStillInnerBit) != 0u) {
                bool isCockpit = stillMaskTier(stillWord) == kStillCockpit;
                float4 hA, hB;
                if (isCockpit) {
                    hA = source.SampleLevel(linearClamp, float3(uvA0, sourceSliceA), 0);
                    hB = peerSource.SampleLevel(linearClamp, float3(uvB0, sourceSlice), 0);
                } else {
                    float2 hUv = clamp(hudSourcePx, sourceRect.xy + 0.5, sourceRect.xy + sourceRect.zw - 0.5) * invTex;
                    hA = source.SampleLevel(linearClamp, float3(hUv, sourceSliceA), 0);
                    hB = peerSource.SampleLevel(linearClamp, float3(hUv, sourceSlice), 0);
                }
                float3 hOutE = lerp(encode(hB.rgb), encode(hA.rgb), 1.0 - fracT);
                return float4(decode(hOutE), lerp(hB.a, hA.a, 1.0 - fracT));
            }
        }
    }

    float2 p = v.uv * float2(workWidth, workHeight) - 0.5;
    float4 flow = float4(0.0, 0.0, 0.0, 0.0);
    float mask = 0.5;
    float2 flowCenter = p;
    bool retimeConverged = false;
    float2 retimeShift = float2(0.0, 0.0);
    [branch] if (retimeFlowEnabled()) {
        float2 refUv = targetUvToRefUv(v.uv);
        float2 pRef = refUv * float2(workWidth, workHeight) - 0.5;
        float dt = fracT - 0.5;
        float2 qPos = pRef;
        [unroll] for (uint it = 0u; it < 2u; ++it) {
            float4 fq = sampleFlowBilinear(qPos);
            qPos = pRef - dt * (fq.zw - fq.xy);
        }
        qPos = clamp(qPos, float2(0.0, 0.0), float2(workWidth - 1u, workHeight - 1u));
        float4 flowMid = sampleFlowBilinear(qPos);
        float res = length(pRef - (qPos + dt * (flowMid.zw - flowMid.xy)));
        float maskMid = 0.5;
        if (res < 1.5) {
            retimeConverged = true;
            retimeShift = qPos - pRef;
            flowCenter = qPos;
            flow = float4(retimeShift + flowMid.xy, retimeShift + flowMid.zw);
            maskMid = sampleMaskBilinear(qPos);
            // Thin static-island guard (A3): if qPos stepped off a near-zero
            // flow island into fast motion, keep the local static flow when
            // unwarped A/B matches better.
            if (length(flowMid.zw - flowMid.xy) > 2.0) {
                float4 flowHere = sampleFlowBilinear(pRef);
                if (length(flowHere.zw - flowHere.xy) < 0.45) {
                    float3 a0Chk = encode(source.SampleLevel(linearClamp, float3(uvA0, sourceSliceA), 0).rgb);
                    float3 b0Chk = encode(peerSource.SampleLevel(linearClamp, float3(uvB0, sourceSlice), 0).rgb);
                    if (max3(abs(a0Chk - b0Chk)) < 0.035) {
                        retimeConverged = false;
                        flowCenter = pRef;
                        flow = float4(flowHere.xy * (2.0 * fracT), flowHere.zw * (2.0 * (1.0 - fracT)));
                        maskMid = sampleMaskBilinear(pRef);
                    }
                }
            }
        } else {
            flowCenter = pRef;
            float4 flow0 = sampleFlowBilinear(pRef);
            flow = float4(flow0.xy * (2.0 * fracT), flow0.zw * (2.0 * (1.0 - fracT)));
            maskMid = sampleMaskBilinear(pRef);
        }
        float wAt = maskMid * (1.0 - fracT);
        float wBt = (1.0 - maskMid) * fracT;
        mask = (wAt + wBt > 1e-5) ? (wAt / (wAt + wBt)) : (1.0 - fracT);
    } else {
        flow = sampleFlowBilinear(p);
        mask = sampleMaskBilinear(p);
    }
    float4 activeFlow = flow * bothValid;
    float2 inverseSize=1.0/float2(workWidth,workHeight);
    float validA = 1.0, validB = 1.0;
    float2 uvA = sourceUV(v.uv + activeFlow.xy * inverseSize, rotationA, sourceFovA, validA);
    float2 uvB = sourceUV(v.uv + activeFlow.zw * inverseSize, rotation, sourceFov, validB);
    float4 a=source.SampleLevel(linearClamp,float3(uvA,sourceSliceA),0);
    float4 b=peerSource.SampleLevel(linearClamp,float3(uvB,sourceSlice),0);
    float effA = validA0 * validA;
    float effB = validB0 * validB;
    float wA = (mask + 1e-3) * effA;
    float wB = (1.0 - mask + 1e-3) * effB;
    float effMask = (wA + wB > 1e-5) ? (wA / (wA + wB)) : mask;
    float3 aE = encode(a.rgb);
    float3 bE = encode(b.rgb);
    bool hudExcludedRife = false;
    [branch] if (hudGlobalBits != 0u) {
        float2 aSamplePx = uvA * texSizeF;
        float2 bSamplePx = uvB * texSizeF;
        bool bOnHud = stillMaskExcludedCoarse(outBPx, bSamplePx, 0u, hudGlobalBits, hudC0, hudPxCoarse, hudSliceBase, stillMax);
        bool aOnHelmet = ((hudGlobalBits & 1u) != 0u) &&
            stillMaskExcludedCoarse(outRawPx, aSamplePx, kStillHelmet, hudGlobalBits, hudCRaw, hudRawCoarse, hudSliceBase, stillMax);
        bool aInBOk = false;
        float2 aInBPx = targetUvToSourcePixel(v.uv + activeFlow.xy * inverseSize, rotation, sourceFov, aInBOk);
        bool aOnCockpit = ((hudGlobalBits & 2u) != 0u) && aInBOk &&
            stillMaskExcludedCoarse(outBPx, aInBPx, kStillCockpit, hudGlobalBits, hudC0, hudPxCoarse, hudSliceBase, stillMax);
        bool aOnHud = aOnHelmet || aOnCockpit;
        if (aOnHud && !bOnHud) {
            effMask = 0.0;
            hudExcludedRife = true;
        } else if (bOnHud && !aOnHud) {
            effMask = 1.0;
            hudExcludedRife = true;
        } else if (aOnHud && bOnHud) {
            b = peerSource.SampleLevel(linearClamp, float3(uvB0, sourceSlice), 0);
            bE = encode(b.rgb);
            effMask = 0.0;
            hudExcludedRife = true;
        }
    }
    float3 outE = lerp(bE, aE, effMask);
    float outA = lerp(b.a, a.a, effMask);
    [branch] if (antiShimmerEnabled() && bothValid > 0.5 && !hudExcludedRife) {
        float flowErr = max3(abs(aE - bE));
        float4 a0 = source.SampleLevel(linearClamp, float3(uvA0, sourceSliceA), 0);
        float4 b0 = peerSource.SampleLevel(linearClamp, float3(uvB0, sourceSlice), 0);
        float3 a0E = encode(a0.rgb);
        float3 b0E = encode(b0.rgb);
        float stableErr = max3(abs(a0E - b0E));
        float flowMag = max(length(activeFlow.xy), length(activeFlow.zw));
        float smallJitterW = (1.0 - smoothstep(0.015, 0.030, stableErr))
                           * (1.0 - smoothstep(0.65, 1.15, flowMag))
                           * smoothstep(0.015, 0.045, flowErr - stableErr);
        float mismatchW = (1.0 - smoothstep(0.025, 0.050, stableErr))
                        * smoothstep(0.055, 0.120, flowErr - stableErr);
        float stableW = max(smallJitterW, mismatchW) * bothValid;
        [branch] if (stableW < 0.5 && flowErr > 0.08 && effMask > 0.15 && effMask < 0.85) {
            int2 c = int2(round(flowCenter));
            float4 medRaw = median5(
                loadFlow(c),
                loadFlow(c + int2(-1, 0)), loadFlow(c + int2(1, 0)),
                loadFlow(c + int2(0, -1)), loadFlow(c + int2(0, 1)));
            float4 medFlow = medRaw;
            if (retimeFlowEnabled()) {
                medFlow = retimeConverged
                    ? float4(retimeShift + medRaw.xy, retimeShift + medRaw.zw)
                    : float4(medRaw.xy * (2.0 * fracT), medRaw.zw * (2.0 * (1.0 - fracT)));
            }
            medFlow *= bothValid;
            float medValidA = 1.0, medValidB = 1.0;
            float2 medUvA = sourceUV(v.uv + medFlow.xy * inverseSize, rotationA, sourceFovA, medValidA);
            float2 medUvB = sourceUV(v.uv + medFlow.zw * inverseSize, rotation, sourceFov, medValidB);
            if (min(medValidA, medValidB) > 0.5) {
                float4 aM = source.SampleLevel(linearClamp, float3(medUvA, sourceSliceA), 0);
                float4 bM = peerSource.SampleLevel(linearClamp, float3(medUvB, sourceSlice), 0);
                float3 aME = encode(aM.rgb);
                float3 bME = encode(bM.rgb);
                float medErr = max3(abs(aME - bME));
                float medW = smoothstep(0.04, 0.10, flowErr - medErr);
                outE = lerp(outE, lerp(bME, aME, effMask), medW);
                outA = lerp(outA, lerp(bM.a, aM.a, effMask), medW);
            }
        }
        if (stableW > 0.0) {
            float wA0 = (1.0 - fracT + 1e-3) * validA0;
            float wB0 = (fracT + 1e-3) * validB0;
            float effMask0 = (wA0 + wB0 > 1e-5) ? (wA0 / (wA0 + wB0)) : (1.0 - fracT);
            float3 stableE = lerp(b0E, a0E, effMask0);
            float stableA = lerp(b0.a, a0.a, effMask0);
            outE = lerp(outE, stableE, stableW);
            outA = lerp(outA, stableA, stableW);
        }
        // Guided [DLSS]: RIFE-first MV disambiguation for translating repeating
        // patterns (chain-link fences, grids, grates, railings).
        // Candidate 1: forward-splatted high-parallax MV from mvSplatSrv (2x2 max)
        // anchored at the exact pixel v.uv and self-verified against gameMotion(bPx),
        // recovering thin moving wires at 1:1 resolution across background holes.
        // Candidate 2: direct 2-step backward MV solve for solid repeating surfaces.
        [branch] if (guidedMvEnabled() && splatWidth > 0u && splatHeight > 0u) {
            float2 bPx = float2(0.0, 0.0);
            float2 aPx = float2(0.0, 0.0);
            float2 dTgt = float2(0.0, 0.0);
            bool haveCand = false;
            int2 mvLo = int2(mvSampleRect.xy);
            int2 mvHi = int2(mvSampleRect.xy + mvSampleRect.zw - 1.0);
            float2 invSample = 1.0 / max(mvSampleRect.zw, float2(1.0, 1.0));
            // Candidate 1: 2x2 max over forward-splatted MV cells.
            float2 sp = v.uv * float2(splatWidth, splatHeight) - 0.5;
            int2 sq = int2(floor(sp));
            int2 sMax = int2(int(splatWidth) - 1, int(splatHeight) - 1);
            uint p00 = mvSplatSrv.Load(int4(clamp(sq, int2(0, 0), sMax), splatEye, 0));
            uint p10 = mvSplatSrv.Load(int4(clamp(sq + int2(1, 0), int2(0, 0), sMax), splatEye, 0));
            uint p01 = mvSplatSrv.Load(int4(clamp(sq + int2(0, 1), int2(0, 0), sMax), splatEye, 0));
            uint p11 = mvSplatSrv.Load(int4(clamp(sq + int2(1, 1), int2(0, 0), sMax), splatEye, 0));
            uint bestPayload = max(max(p00, p10), max(p01, p11));
            if (bestPayload != 0u) {
                uint shift = (mvSampleRect.z > 4095.5 || mvSampleRect.w > 4095.5) ? 1u : 0u;
                int2 sTex = clamp(mvLo + (int2(bestPayload & 0xFFFu, (bestPayload >> 12u) & 0xFFFu) << shift), mvLo, mvHi);
                float2 sRaw = gameMotion.Load(int4(sTex, 0, 0));
                if (all(isfinite(sRaw))) {
                    float2 sMv = sRaw * mvScale + mvJitterDelta;
                    float sMag = length(sMv);
                    if (sMag > 2048.0) sMv *= (2048.0 / sMag);
                    float2 sBPx = mvOutputRect.xy + ((float2(sTex) + 0.5 - mvSampleRect.xy) * invSample) * mvOutputRect.zw;
                    bool sBOk = false, sAOk = false;
                    float2 sBTgt = sourcePixelToTargetUv(sBPx, rotation, sourceFov, sBOk);
                    float2 sATgt = sourcePixelToTargetUv(sBPx + sMv, rotationA, sourceFovA, sAOk);
                    if (sBOk && sAOk) {
                        float2 sDTgt = sATgt - sBTgt;
                        float2 candBTgt = v.uv - (1.0 - fracT) * sDTgt;
                        bool bOk = false, mvOk = false, aOk = false;
                        int2 mvTexel = int2(0, 0);
                        float2 candBPx = targetUvToSourcePixel(candBTgt, rotation, sourceFov, bOk);
                        float2 mvAtB = bOk ? sampleGameMotionPx(candBPx, mvTexel, mvOk) : float2(0.0, 0.0);
                        float selfTol = max(3.5, 0.22 * length(sMv));
                        if (bOk && mvOk && length(mvAtB - sMv) <= selfTol) {
                            float2 candAPx = candBPx + mvAtB;
                            float2 candATgt = sourcePixelToTargetUv(candAPx, rotationA, sourceFovA, aOk);
                            if (aOk && pixelInsideSourceRect(candBPx) && pixelInsideSourceRect(candAPx)) {
                                bPx = candBPx;
                                aPx = candAPx;
                                dTgt = candATgt - candBTgt;
                                haveCand = true;
                            }
                        }
                    }
                }
            }
            // Candidate 2: direct 2-step backward MV solve for solid repeating surfaces.
            if (!haveCand && stableW < 0.5) {
                float2 curTgtUv = v.uv;
                bool solveOk = true;
                [loop] for (uint iter = 0u; iter < 2u; ++iter) {
                    bool bOk = false, mvOk = false, aOk = false;
                    int2 mvTexel = int2(0, 0);
                    float2 iterBPx = targetUvToSourcePixel(curTgtUv, rotation, sourceFov, bOk);
                    if (!bOk) { solveOk = false; break; }
                    float2 iterMv = sampleGameMotionPx(iterBPx, mvTexel, mvOk);
                    if (!mvOk) { solveOk = false; break; }
                    float2 iterATgt = sourcePixelToTargetUv(iterBPx + iterMv, rotationA, sourceFovA, aOk);
                    if (!aOk) { solveOk = false; break; }
                    curTgtUv = v.uv - (1.0 - fracT) * (iterATgt - curTgtUv);
                }
                if (solveOk) {
                    bool bOk = false, mvOk = false, aOk = false;
                    int2 mvTexel = int2(0, 0);
                    float2 candBPx = targetUvToSourcePixel(curTgtUv, rotation, sourceFov, bOk);
                    float2 candMv = bOk ? sampleGameMotionPx(candBPx, mvTexel, mvOk) : float2(0.0, 0.0);
                    float2 candAPx = candBPx + candMv;
                    float2 candATgt = (bOk && mvOk) ? sourcePixelToTargetUv(candAPx, rotationA, sourceFovA, aOk) : float2(0.0, 0.0);
                    if (bOk && mvOk && aOk && pixelInsideSourceRect(candBPx) && pixelInsideSourceRect(candAPx)) {
                        float2 candDTgt = candATgt - curTgtUv;
                        float solveResPx = length((v.uv - (1.0 - fracT) * candDTgt - curTgtUv) * sourceRect.zw);
                        if (solveResPx < 1.5) {
                            bPx = candBPx;
                            aPx = candAPx;
                            dTgt = candDTgt;
                            haveCand = true;
                        }
                    }
                }
            }
            if (haveCand) {
                float2 rifeSpanPx = (activeFlow.xy - activeFlow.zw) * (sourceRect.zw * inverseSize);
                float2 mvSpanPx = dTgt * sourceRect.zw;
                float flowDiffPx = length(rifeSpanPx - mvSpanPx);
                if (flowDiffPx > 2.5) {
                    bool mvBOnHud = false, mvAOnHud = false;
                    [branch] if (hudGlobalBits != 0u) {
                        mvBOnHud = stillMaskExcludedCoarse(outBPx, bPx, 0u, hudGlobalBits, hudC0, hudPxCoarse, hudSliceBase, stillMax);
                        bool mvAOnHelmet = ((hudGlobalBits & 1u) != 0u) &&
                            stillMaskExcludedCoarse(outRawPx, aPx, kStillHelmet, hudGlobalBits, hudCRaw, hudRawCoarse, hudSliceBase, stillMax);
                        bool mvATgtOk = false;
                        float2 mvATgt = sourcePixelToTargetUv(aPx, rotationA, sourceFovA, mvATgtOk);
                        bool mvAInBOk = false;
                        float2 mvAInBPx = mvATgtOk ? targetUvToSourcePixel(mvATgt, rotation, sourceFov, mvAInBOk) : float2(0.0, 0.0);
                        bool mvAOnCockpit = ((hudGlobalBits & 2u) != 0u) && mvAInBOk &&
                            stillMaskExcludedCoarse(outBPx, mvAInBPx, kStillCockpit, hudGlobalBits, hudC0, hudPxCoarse, hudSliceBase, stillMax);
                        mvAOnHud = mvAOnHelmet || mvAOnCockpit;
                    }
                    if (!(mvAOnHud && mvBOnHud)) {
                    float4 aMv = source.SampleLevel(linearClamp, float3(aPx * invTex, sourceSliceA), 0);
                    float4 bMv = peerSource.SampleLevel(linearClamp, float3(bPx * invTex, sourceSlice), 0);
                    float3 aMvE = encode(aMv.rgb);
                    float3 bMvE = encode(bMv.rgb);
                    float mvErr = max3(abs(aMvE - bMvE));
                    float mvCmpErr = mvErr;
                    if (mvErr > 0.04) {
                        float3 aLow = float3(0.0, 0.0, 0.0);
                        float3 bLow = float3(0.0, 0.0, 0.0);
                        [unroll] for (uint k = 0u; k < 4u; ++k) {
                            float2 o = float2((k & 1u) != 0u ? 0.5 : -0.5, (k & 2u) != 0u ? 0.5 : -0.5);
                            aLow += encode(source.SampleLevel(linearClamp, float3((aPx + o) * invTex, sourceSliceA), 0).rgb);
                            bLow += encode(peerSource.SampleLevel(linearClamp, float3((bPx + o) * invTex, sourceSlice), 0).rgb);
                        }
                        mvCmpErr = min(mvErr, max3(abs(aLow - bLow)) * 0.25);
                    }
                    if (mvCmpErr < 0.095) {
                        bool rifeFailed = flowErr > mvCmpErr + 0.045;
                        bool staticFg = false;
                        if (!rifeFailed && stableErr < 0.035 && length(rifeSpanPx) < 1.5 && flowErr < 0.04) {
                            float2 b0Px = uvB0 * texSizeF;
                            float3 fL = encode(peerSource.SampleLevel(linearClamp, float3((b0Px + float2(-2.0, 0.0)) * invTex, sourceSlice), 0).rgb);
                            float3 fR = encode(peerSource.SampleLevel(linearClamp, float3((b0Px + float2( 2.0, 0.0)) * invTex, sourceSlice), 0).rgb);
                            float3 fU = encode(peerSource.SampleLevel(linearClamp, float3((b0Px + float2( 0.0,-2.0)) * invTex, sourceSlice), 0).rgb);
                            float3 fD = encode(peerSource.SampleLevel(linearClamp, float3((b0Px + float2( 0.0, 2.0)) * invTex, sourceSlice), 0).rgb);
                            staticFg = max(max3(abs(fR - fL)), max3(abs(fD - fU))) > 0.05;
                        }
                        bool acceptMv = rifeFailed;
                        if (!acceptMv && length(mvSpanPx) > 3.0 && !staticFg) {
                            float3 bL = encode(peerSource.SampleLevel(linearClamp, float3((bPx + float2(-1.5, 0.0)) * invTex, sourceSlice), 0).rgb);
                            float3 bR = encode(peerSource.SampleLevel(linearClamp, float3((bPx + float2( 1.5, 0.0)) * invTex, sourceSlice), 0).rgb);
                            float3 bU = encode(peerSource.SampleLevel(linearClamp, float3((bPx + float2( 0.0,-1.5)) * invTex, sourceSlice), 0).rgb);
                            float3 bD = encode(peerSource.SampleLevel(linearClamp, float3((bPx + float2( 0.0, 1.5)) * invTex, sourceSlice), 0).rgb);
                            float mvContrast = max(max3(abs(bR - bL)), max3(abs(bD - bU)));
                            acceptMv = mvContrast > 0.05;
                        }
                        if (acceptMv) {
                            float mvW = smoothstep(2.5, 5.0, flowDiffPx)
                                      * (1.0 - smoothstep(0.055, 0.095, mvCmpErr))
                                      * bothValid;
                            float mvMask = mvAOnHud ? 0.0 : (mvBOnHud ? 1.0 : (1.0 - fracT));
                            float3 mvOutE = lerp(bMvE, aMvE, mvMask);
                            float mvOutA = lerp(bMv.a, aMv.a, mvMask);
                            outE = lerp(outE, mvOutE, mvW);
                            outA = lerp(outA, mvOutA, mvW);
                        }
                    }
                    }
                }
            }
        }
    }
    return float4(decode(outE), outA);
}
