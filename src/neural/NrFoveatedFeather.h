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
};
Texture2D<float4>   resolved : register(t0);
Texture2D<float4>   original : register(t2);
RWTexture2D<float4> target   : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (id.x >= width || id.y >= height) return;
    const float2 uv = (float2(id.xy) + 0.5) / float2(width, height);
    float w = 1.0;
    if (elliptical != 0u) {
        const float2 e_pos = (uv - 0.5) * 2.0;
        const float e_dist = length(e_pos);
        const float f_rad = clamp(max(feather_u, feather_v) * 2.0, 0.02, 0.95);
        const float inner_r = clamp(1.0 - f_rad, 0.05, 0.99);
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
    target[id.xy] = lerp(orig, res, w);
}
)";
