// OFXR Foveated DLSS - Feathered center + periphery composite compute shader.

cbuffer CompositeParams : register(b0)
{
    uint2 eye_out_origin;    // absolute top-left in game's Output texture
    uint2 eye_out_size;      // eye output dimensions (W, H)

    // Subrect UV mapping for PeriphTex (either [0,1] for private periphery DLSS
    // output, or the game's render color subrect when Periphery = Off / Bilinear).
    float2 periph_uv_origin;
    float2 periph_uv_extent;
    float2 periph_uv_min;
    float2 periph_uv_max;

    // Exact normalized UV span of the evaluated center crop inside this eye.
    float2 eval_uv_origin;   // (eval_u0, eval_v0)
    float2 eval_uv_inv_size; // (1 / (eval_u1 - eval_u0), 1 / (eval_v1 - eval_v0))

    // Visible center box bounds in normalized eye UV [0, 1].
    float4 disp_bounds;      // (disp_u0, disp_v0, disp_u1, disp_v1)

    // Feather ramp width in normalized eye UV.
    float2 feather_uv;       // (feather_u, feather_v)

    uint debug_box;          // non-zero draws a crisp border around disp_bounds
    uint elliptical_mask;    // non-zero blends with an elliptical lens mask instead of sharp box corners
};

Texture2D<float4> PeriphTex : register(t0);
Texture2D<float4> CenterTex : register(t1);
RWTexture2D<float4> OutColor : register(u0);

SamplerState LinearClamp : register(s0);

[numthreads(8, 8, 1)]
void CSCompositeFoveated(uint3 dtid : SV_DispatchThreadID)
{
    if (dtid.x >= eye_out_size.x || dtid.y >= eye_out_size.y)
        return;

    const float2 inv_size = 1.0f / float2(eye_out_size);
    const float2 uv = (float2(dtid.xy) + 0.5f) * inv_size;

    // Sample periphery (or bilinear input color when periphery DLSS is off).
    const float2 p_uv = clamp(periph_uv_origin + uv * periph_uv_extent, periph_uv_min, periph_uv_max);
    const float4 periph = PeriphTex.SampleLevel(LinearClamp, p_uv, 0.0f);

    float4 result = periph;
    const float2 center_uv = 0.5f * (disp_bounds.xy + disp_bounds.zw);
    const float2 half_size = max(0.5f * (disp_bounds.zw - disp_bounds.xy), float2(1e-5f, 1e-5f));
    const float2 e_pos = (uv - center_uv) / half_size;
    const float e_dist = length(e_pos);
    const float2 feather_frac = clamp(feather_uv / half_size, float2(0.001f, 0.001f), float2(0.95f, 0.95f));
    const float inner_r = clamp(1.0f - max(feather_frac.x, feather_frac.y), 0.05f, 0.995f);

    if (elliptical_mask != 0u)
    {
        if (e_dist < 1.0f)
        {
            const float weight = 1.0f - smoothstep(inner_r, 1.0f, e_dist);
            const float2 c_uv = saturate((uv - eval_uv_origin) * eval_uv_inv_size);
            const float4 center = CenterTex.SampleLevel(LinearClamp, c_uv, 0.0f);
            result = lerp(periph, center, weight);
        }
    }
    else
    {
        // Compute smooth feathered weight inside the visible rectangular center box.
        const float dx = min(uv.x - disp_bounds.x, disp_bounds.z - uv.x);
        const float dy = min(uv.y - disp_bounds.y, disp_bounds.w - uv.y);
        if (dx > 0.0f && dy > 0.0f)
        {
            const float wx = smoothstep(0.0f, feather_uv.x, dx);
            const float wy = smoothstep(0.0f, feather_uv.y, dy);
            const float weight = wx * wy;

            // Sub-pixel exact mapping into the evaluated center DLSS output.
            const float2 c_uv = saturate((uv - eval_uv_origin) * eval_uv_inv_size);
            const float4 center = CenterTex.SampleLevel(LinearClamp, c_uv, 0.0f);
            result = lerp(periph, center, weight);
        }
    }

    // Optional debug outline for in-headset center-region tuning.
    if (debug_box != 0u)
    {
        if (elliptical_mask != 0u)
        {
            const float2 grad_uv = e_pos / (max(e_dist, 1e-5f) * half_size);
            const float px_step = max(length(grad_uv * inv_size), 1e-5f);
            if (abs(e_dist - 1.0f) <= 2.0f * px_step)
            {
                result = float4(0.15f, 0.85f, 1.0f, result.a);
            }
            else if (abs(e_dist - inner_r) <= px_step)
            {
                result = lerp(result, float4(0.35f, 1.0f, 0.55f, result.a), 0.55f);
            }
        }
        else
        {
            const float px = inv_size.x;
            const float py = inv_size.y;
            const bool in_x = uv.x >= (disp_bounds.x - 2.0f * px) && uv.x <= (disp_bounds.z + 2.0f * px);
            const bool in_y = uv.y >= (disp_bounds.y - 2.0f * py) && uv.y <= (disp_bounds.w + 2.0f * py);
            const bool on_outer =
                (in_y && (abs(uv.x - disp_bounds.x) <= 2.0f * px || abs(uv.x - disp_bounds.z) <= 2.0f * px)) ||
                (in_x && (abs(uv.y - disp_bounds.y) <= 2.0f * py || abs(uv.y - disp_bounds.w) <= 2.0f * py));
            if (on_outer)
            {
                result = float4(0.15f, 0.85f, 1.0f, result.a);
            }
            else
            {
                const float inner_x0 = disp_bounds.x + feather_uv.x;
                const float inner_x1 = disp_bounds.z - feather_uv.x;
                const float inner_y0 = disp_bounds.y + feather_uv.y;
                const float inner_y1 = disp_bounds.w - feather_uv.y;
                const bool in_ix = uv.x >= inner_x0 && uv.x <= inner_x1;
                const bool in_iy = uv.y >= inner_y0 && uv.y <= inner_y1;
                const bool on_inner =
                    (in_iy && (abs(uv.x - inner_x0) <= px || abs(uv.x - inner_x1) <= px)) ||
                    (in_ix && (abs(uv.y - inner_y0) <= py || abs(uv.y - inner_y1) <= py));
                if (on_inner)
                {
                    result = lerp(result, float4(0.35f, 1.0f, 0.55f, result.a), 0.55f);
                }
            }
        }
    }

    OutColor[eye_out_origin + dtid.xy] = result;
}
