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
};
Texture2DArray<float4> source : register(t0);
Texture2DArray<float4> peerSource : register(t1);
Buffer<float> result : register(t2);
Texture2DArray<float2> gameMotion : register(t3);
Texture2DArray<uint> mvSplatSrv : register(t4);
RWBuffer<float> packed : register(u0);
RWTexture2DArray<uint> mvSplatUav : register(u3);
SamplerState linearClamp : register(s0);
uint proxyMode() { return proxy & 3u; }
bool antiShimmerEnabled() { return (proxy & 4u) != 0u; }
bool guidedMvEnabled() { return (proxy & 8u) != 0u; }
bool retimeFlowEnabled() { return (proxy & 16u) != 0u; }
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
float4 unpack(Vertex v):SV_Target {
    float2 p = v.uv * float2(workWidth, workHeight) - 0.5;
    float fracT = outputFraction();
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
    float validA0 = 1.0, validB0 = 1.0;
    float2 uvA0 = sourceUV(v.uv, rotationA, sourceFovA, validA0);
    float2 uvB0 = sourceUV(v.uv, rotation, sourceFov, validB0);
    float bothValid = min(validA0, validB0);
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
    float3 outE = lerp(bE, aE, effMask);
    float outA = lerp(b.a, a.a, effMask);
    [branch] if (antiShimmerEnabled() && bothValid > 0.5) {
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
                    float2 invTex = 1.0 / float2(textureWidth, textureHeight);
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
                            float2 b0Px = uvB0 * float2(textureWidth, textureHeight);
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
                            float3 mvOutE = lerp(bMvE, aMvE, 1.0 - fracT);
                            float mvOutA = lerp(bMv.a, aMv.a, 1.0 - fracT);
                            outE = lerp(outE, mvOutE, mvW);
                            outA = lerp(outA, mvOutA, mvW);
                        }
                    }
                }
            }
        }
    }
    return float4(decode(outE), outA);
}
