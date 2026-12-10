#pragma once
// Feathers a foveated Neural Rendering crop back onto the untouched original crop
// so copying only the foveal rect into the full eye texture has zero visible seam.
inline constexpr char kNrFoveatedFeatherShader[] = R"(
cbuffer Params : register(b0) {
    uint  mode;
    float white;
    uint  width;
    uint  height;
    float feather_u;
    float feather_v;
    uint  elliptical;
    float max_ratio;
    uint  debug_box;
};
Texture2D<float4>   resolved : register(t0);
Texture2D<float4>   original : register(t2);
RWTexture2D<float4> target   : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= height) return;
    const float2 uv = (float2(id.xy) + 0.5) / float2(width, height);
    float w = 1.0;
    float e_dist = 0.0;
    float inner_r = 1.0;
    float2 e_pos = float2(0.0, 0.0);
    if (elliptical != 0u) {
        e_pos = (uv - 0.5) * 2.0;
        e_dist = length(e_pos);
        const float f_rad = clamp(max(feather_u, feather_v) * 2.0, 0.02, 0.95);
        inner_r = clamp(1.0 - f_rad, 0.05, 0.99);
        w = (e_dist < 1.0) ? (1.0 - smoothstep(inner_r, 1.0, e_dist)) : 0.0;
    } else {
        const float dx = min(uv.x, 1.0 - uv.x);
        const float dy = min(uv.y, 1.0 - uv.y);
        const float wx = smoothstep(0.0, max(feather_u, 0.002), dx);
        const float wy = smoothstep(0.0, max(feather_v, 0.002), dy);
        w = wx * wy;
    }
    const float4 orig = original.Load(int3(id.xy, 0));
    const float4 res  = resolved.Load(int3(id.xy, 0));
    float4 outColor = lerp(orig, res, w);
    if (debug_box != 0u) {
        if (elliptical != 0u) {
            const float2 grad = e_pos / max(e_dist, 1e-5);
            const float px_step = max(length(grad * (2.0 / float2(width, height))), 1e-5);
            if (abs(e_dist - 1.0) <= 2.5 * px_step) {
                outColor = float4(0.15, 0.85, 1.0, outColor.a);
            } else if (abs(e_dist - inner_r) <= 1.5 * px_step) {
                outColor = lerp(outColor, float4(0.35, 1.0, 0.55, outColor.a), 0.55);
            }
        } else {
            const bool on_outer = (id.x < 3u || id.x + 3u >= width || id.y < 3u || id.y + 3u >= height);
            if (on_outer) {
                outColor = float4(0.15, 0.85, 1.0, outColor.a);
            } else {
                const float px = 1.0 / float(width);
                const float py = 1.0 / float(height);
                const float fu = max(feather_u, 0.002);
                const float fv = max(feather_v, 0.002);
                const bool in_ix = uv.x >= (fu - px) && uv.x <= (1.0 - fu + px);
                const bool in_iy = uv.y >= (fv - py) && uv.y <= (1.0 - fv + py);
                const bool on_inner =
                    (in_iy && (abs(uv.x - fu) <= 1.5 * px || abs(uv.x - (1.0 - fu)) <= 1.5 * px)) ||
                    (in_ix && (abs(uv.y - fv) <= 1.5 * py || abs(uv.y - (1.0 - fv)) <= 1.5 * py));
                if (on_inner) {
                    outColor = lerp(outColor, float4(0.35, 1.0, 0.55, outColor.a), 0.55);
                }
            }
        }
    }
    target[id.xy] = outColor;
}
)";
