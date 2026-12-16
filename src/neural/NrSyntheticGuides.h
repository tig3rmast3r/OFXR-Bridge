#pragma once
// Self-contained GPU optical-flow + fallback depth shaders for Post-tonemap
// Neural Rendering on non-DLSS games (where no game DLSS depth/MV guides exist).

inline constexpr char kNrSyntheticFlowCoarseShader[] = R"(
cbuffer Params : register(b0) {
    uint  mode;
    float white;
    uint  width;        // flowW
    uint  height;       // flowH
    float transfer;
    float colour;
    uint  debug;
    float maxRatio;
    uint  passthrough;  // 1 = prevColor valid, 0 = output zero motion
    float mvScaleX;
    float mvScaleY;
    uint  guideWidth;   // workW
    uint  guideHeight;  // workH
};
Texture2D<float4>   curColor  : register(t0);
Texture2D<float4>   prevColor : register(t1);
RWTexture2D<float4> flowOut   : register(u0);
SamplerState        gLinear   : register(s0);

static const float3 kLuma = float3(0.2126, 0.7152, 0.0722);

float lumaAt(Texture2D<float4> tex, float2 uv) {
    return dot(tex.SampleLevel(gLinear, uv, 0).rgb, kLuma);
}

struct Patch5 {
    float4 c;
    float mid;
};

Patch5 samplePatch(Texture2D<float4> tex, float2 uv, float2 inv) {
    Patch5 p;
    p.c = float4(
        lumaAt(tex, uv + float2(-2.0, -2.0) * inv),
        lumaAt(tex, uv + float2( 2.0, -2.0) * inv),
        lumaAt(tex, uv + float2(-2.0,  2.0) * inv),
        lumaAt(tex, uv + float2( 2.0,  2.0) * inv)
    );
    p.mid = lumaAt(tex, uv);
    return p;
}

float patchSad(Patch5 a, Patch5 b) {
    float4 d = abs(a.c - b.c);
    return (d.x + d.y + d.z + d.w + abs(a.mid - b.mid)) * 0.2;
}

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= height) return;
    if (passthrough == 0u || guideWidth == 0u || guideHeight == 0u) {
        flowOut[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    const float2 inv = 1.0 / float2(guideWidth, guideHeight);
    const float2 uv = (float2(id.xy) + 0.5) / float2(width, height);
    const Patch5 curP = samplePatch(curColor, uv, inv);

    // Reject flat / low-contrast regions so sky, walls, and HUD don't shimmer.
    const float lo = min(min(min(curP.c.x, curP.c.y), min(curP.c.z, curP.c.w)), curP.mid);
    const float hi = max(max(max(curP.c.x, curP.c.y), max(curP.c.z, curP.c.w)), curP.mid);
    if ((hi - lo) < 0.008) {
        flowOut[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    const float zeroErr = patchSad(curP, samplePatch(prevColor, uv, inv));
    if (zeroErr < 0.006) {
        flowOut[id.xy] = float4(0.0, 0.0, 0.0, 0.0);
        return;
    }

    // 6-level logarithmic search (step 32 -> 16 -> 8 -> 4 -> 2 -> 1 px) covers
    // +-63 px in work resolution with 1-px accuracy. Motion vector = prevPos - curPos.
    static const float2 kDirs[8] = {
        float2( 1,  0), float2(-1,  0), float2( 0,  1), float2( 0, -1),
        float2( 1,  1), float2(-1,  1), float2( 1, -1), float2(-1, -1)
    };
    float2 bestOff = float2(0.0, 0.0);
    float bestErr = zeroErr;

    [unroll]
    for (int level = 0; level < 6; ++level) {
        const float stepPx = float(32 >> level);
        float2 levelBest = bestOff;
        float levelErr = bestErr;
        [unroll]
        for (int d = 0; d < 8; ++d) {
            const float2 cand = bestOff + kDirs[d] * stepPx;
            const float2 puv = uv + cand * inv;
            if (puv.x < 0.0 || puv.x > 1.0 || puv.y < 0.0 || puv.y > 1.0) continue;
            const float err = patchSad(curP, samplePatch(prevColor, puv, inv));
            if (err < levelErr) {
                levelErr = err;
                levelBest = cand;
            }
        }
        bestOff = levelBest;
        bestErr = levelErr;
    }

    // Require clear improvement over zero motion to suppress sensor/noise drift.
    if (bestErr >= zeroErr * 0.85) {
        bestOff = float2(0.0, 0.0);
    }
    flowOut[id.xy] = float4(bestOff, 0.0, 0.0);
}
)";

inline constexpr char kNrSyntheticGuidesShader[] = R"(
cbuffer Params : register(b0) {
    uint  mode;
    float white;
    uint  width;
    uint  height;
    float transfer;
    float colour;
    uint  debug;
    float maxRatio;
    uint  passthrough;  // 1 = sample external depthIn (t1), 0 = constant 0.5 depth
    float mvScaleX;
    float mvScaleY;
    uint  guideWidth;
    uint  guideHeight;
    uint  compareMode;
    float compareSplit;
    float compareZoom;
    uint  compareSwap;
    uint  depthX;
    uint  depthY;
    uint  depthWidth;
    uint  depthHeight;
};
Texture2D<float4>   flowCoarse : register(t0);
Texture2D<float4>   depthIn    : register(t1);
RWTexture2D<float4> depthOut   : register(u0);
RWTexture2D<float4> motionOut  : register(u1);
SamplerState        gLinear    : register(s0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= height) return;
    const float2 uv = (float2(id.xy) + 0.5) / float2(width, height);
    const float2 mv = flowCoarse.SampleLevel(gLinear, uv, 0).xy;
    if (passthrough != 0u && depthWidth > 0u && depthHeight > 0u) {
        const uint2 dp = uint2(depthX, depthY) +
            min(uint2(uv * float2(depthWidth, depthHeight)), uint2(depthWidth - 1u, depthHeight - 1u));
        depthOut[id.xy] = depthIn.Load(int3(dp, 0));
    } else {
        depthOut[id.xy] = float4(0.5, 0.0, 0.0, 1.0);
    }
    motionOut[id.xy] = float4(mv, 0.0, 0.0);
}
)";
