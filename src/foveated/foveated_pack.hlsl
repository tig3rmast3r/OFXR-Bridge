// OFXR Foveated DLSS - Input crop packing and periphery downsampling compute shaders.

cbuffer PackParams : register(b0)
{
    uint2 dst_size;          // destination scratch texture dimensions
    uint2 src_color_origin;  // source origin in game input color
    uint2 src_depth_origin;  // source origin in game depth
    uint2 src_mv_origin;     // source origin in game motion vectors
    uint2 src_bias_origin;   // source origin in game bias/reactive mask
    uint2 src_color_extent;  // source region extent (for downsampling / clamping)
    uint2 src_depth_extent;
    uint2 src_mv_extent;
    uint2 src_bias_extent;
    uint2 src_color_max;     // max valid texel index (tex_w - 1, tex_h - 1)
    uint2 src_depth_max;
    uint2 src_mv_max;
    uint2 src_bias_max;
    float2 mv_delta;         // Phase 2 dynamic gaze shift compensation (0,0 in Fixed)
    uint flags;              // bit0: has_bias, bit1: skip_mv_in_main_pack
    uint reserved0;
};

Texture2D<float4> SrcColor : register(t0);
Texture2D<float4> SrcDepth : register(t1);
Texture2D<float4> SrcMv    : register(t2);
Texture2D<float4> SrcBias  : register(t3);

RWTexture2D<float4> DstColor : register(u0);
RWTexture2D<float>  DstDepth : register(u1);
RWTexture2D<float2> DstMv    : register(u2);
RWTexture2D<float>  DstBias  : register(u3);

SamplerState LinearClamp : register(s0);

// Exact 1:1 zero-origin crop pack for the center DLSS feature.
// Eliminates DLSS.Input.MV.Subrect.Base moving-head shimmer.
[numthreads(8, 8, 1)]
void CSPackCenterCrop(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= dst_size.x || dtid.y >= dst_size.y)
        return;

    const uint2 c_pos = min(src_color_origin + dtid.xy, src_color_max);
    const uint2 d_pos = min(src_depth_origin + dtid.xy, src_depth_max);

    DstColor[dtid.xy] = SrcColor.Load(int3(c_pos, 0));
    DstDepth[dtid.xy] = SrcDepth.Load(int3(d_pos, 0)).x;

    if ((flags & 2u) == 0u)
    {
        const uint2 m_pos = min(src_mv_origin + dtid.xy, src_mv_max);
        const float2 mv = SrcMv.Load(int3(m_pos, 0)).xy + mv_delta;
        DstMv[dtid.xy] = mv;
    }

    if ((flags & 1u) != 0u)
    {
        const uint2 b_pos = min(src_bias_origin + dtid.xy, src_bias_max);
        DstBias[dtid.xy] = SrcBias.Load(int3(b_pos, 0)).x;
    }
}

// Standalone motion-vector pack used when the game provides full-output-resolution
// motion vectors (MVLowRes == 0), where MV crop dimensions differ from render crop.
[numthreads(8, 8, 1)]
void CSPackCenterMvFullRes(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= dst_size.x || dtid.y >= dst_size.y)
        return;

    const float2 uv = (float2(dtid.xy) + 0.5f) / float2(dst_size);
    const uint2 rel = uint2(uv * float2(src_mv_extent));
    const uint2 m_pos = min(src_mv_origin + min(rel, src_mv_extent - 1u), src_mv_max);
    DstMv[dtid.xy] = SrcMv.Load(int3(m_pos, 0)).xy + mv_delta;
}

// Periphery downsampler (used when periphery_scale < 100%).
// Bilinearly filters color and bias; point-samples depth and motion vectors so
// object silhouettes and depth discontinuities are never smeared across boundaries.
[numthreads(8, 8, 1)]
void CSDownsamplePeriphery(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= dst_size.x || dtid.y >= dst_size.y)
        return;

    const float2 uv = (float2(dtid.xy) + 0.5f) / float2(dst_size);

    // Bilinear sample for color inside the exact eye subrect (clamped half-texel inside).
    const float2 c_tex_dim = float2(src_color_max + 1u);
    const float2 c_min = (float2(src_color_origin) + 0.5f) / c_tex_dim;
    const float2 c_max = (float2(src_color_origin + src_color_extent) - 0.5f) / c_tex_dim;
    const float2 c_uv = clamp(lerp(c_min, c_max, uv), c_min, c_max);
    DstColor[dtid.xy] = SrcColor.SampleLevel(LinearClamp, c_uv, 0.0f);

    // Point sample for depth (nearest texel inside the eye subrect).
    const uint2 d_rel = min(uint2(uv * float2(src_depth_extent)), src_depth_extent - 1u);
    const uint2 d_pos = min(src_depth_origin + d_rel, src_depth_max);
    DstDepth[dtid.xy] = SrcDepth.Load(int3(d_pos, 0)).x;

    // Point sample for motion vectors.
    if ((flags & 2u) == 0u)
    {
        const uint2 m_rel = min(uint2(uv * float2(src_mv_extent)), src_mv_extent - 1u);
        const uint2 m_pos = min(src_mv_origin + m_rel, src_mv_max);
        DstMv[dtid.xy] = SrcMv.Load(int3(m_pos, 0)).xy;
    }

    if ((flags & 1u) != 0u)
    {
        const float2 b_tex_dim = float2(src_bias_max + 1u);
        const float2 b_min = (float2(src_bias_origin) + 0.5f) / b_tex_dim;
        const float2 b_max = (float2(src_bias_origin + src_bias_extent) - 0.5f) / b_tex_dim;
        const float2 b_uv = clamp(lerp(b_min, b_max, uv), b_min, b_max);
        DstBias[dtid.xy] = SrcBias.SampleLevel(LinearClamp, b_uv, 0.0f).x;
    }
}

// Generic single-resource 2D point crop / point downsample for Ray Reconstruction
// auxiliary G-buffers (albedo, normals, roughness, hit distance, specular MV, masks).
// flags bit2 (4): 0 = exact 1:1 center crop, 1 = point-sampled periphery downsample.
[numthreads(8, 8, 1)]
void CSPackAux2D(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= dst_size.x || dtid.y >= dst_size.y)
        return;

    uint2 pos;
    if ((flags & 4u) == 0u)
    {
        pos = min(src_color_origin + dtid.xy, src_color_max);
    }
    else
    {
        const float2 uv = (float2(dtid.xy) + 0.5f) / float2(dst_size);
        const uint2 rel = min(uint2(uv * float2(src_color_extent)), src_color_extent - 1u);
        pos = min(src_color_origin + rel, src_color_max);
    }
    DstColor[dtid.xy] = SrcColor.Load(int3(pos, 0));
}
