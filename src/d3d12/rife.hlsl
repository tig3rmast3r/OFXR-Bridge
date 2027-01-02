cbuffer Params : register(b0) {
    float4 rotation;
    float4 sourceFov;
    float4 targetFov;
    float4 sourceRect;
    uint workWidth, workHeight, sourceSlice, planeOffset;
    uint textureWidth, textureHeight, proxy, sourceSliceA;
    float4 rotationA;
    float4 sourceFovA;
};
Texture2DArray<float4> source : register(t0);
Texture2DArray<float4> peerSource : register(t1);
Buffer<float> result : register(t2);
RWBuffer<float> packed : register(u0);
SamplerState linearClamp : register(s0);
uint proxyMode() { return proxy & 3u; }
bool antiShimmerEnabled() { return (proxy & 4u) != 0u; }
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
float4 unpack(Vertex v):SV_Target {
    float2 p=v.uv*float2(workWidth,workHeight)-.5,f=frac(p);int2 q=int2(floor(p));
    float4 flow=lerp(lerp(loadFlow(q),loadFlow(q+int2(1,0)),f.x),lerp(loadFlow(q+int2(0,1)),loadFlow(q+1),f.x),f.y);
    float mask=saturate(lerp(lerp(loadMask(q),loadMask(q+int2(1,0)),f.x),lerp(loadMask(q+int2(0,1)),loadMask(q+1),f.x),f.y));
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
            int2 c = int2(round(p));
            float4 medFlow = median5(
                loadFlow(c),
                loadFlow(c + int2(-1, 0)), loadFlow(c + int2(1, 0)),
                loadFlow(c + int2(0, -1)), loadFlow(c + int2(0, 1))) * bothValid;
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
            float fracT = outputFraction();
            float wA0 = (1.0 - fracT + 1e-3) * validA0;
            float wB0 = (fracT + 1e-3) * validB0;
            float effMask0 = (wA0 + wB0 > 1e-5) ? (wA0 / (wA0 + wB0)) : (1.0 - fracT);
            float3 stableE = lerp(b0E, a0E, effMask0);
            float stableA = lerp(b0.a, a0.a, effMask0);
            outE = lerp(outE, stableE, stableW);
            outA = lerp(outA, stableA, stableW);
        }
    }
    return float4(decode(outE), outA);
}
